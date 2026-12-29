// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// gta4l read-only block publication policy.
//
// This header is shared by the C++ IOBlockStorageDevice adapter and the
// host-only policy harness. The functions here contain no IOKit and no
// transport access: they decide the diagnostic mode, pre-validate a request,
// format the bounded P5 report and check the whole-media geometry. The
// adapter maps their results to IOReturn and performs the controller calls.
#ifndef GTA4L_EMMC_BLOCK_H
#define GTA4L_EMMC_BLOCK_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GTA4L_EMMC_BLOCK_BOOT_ARG "gta4l-emmc-block"
#define GTA4L_EMMC_BLOCK_PROBE_ARG "gta4l-emmc-probe"
#define GTA4L_EMMC_BLOCK_PARTOBS_ARG "gta4l-emmc-partobs"
#define GTA4L_EMMC_BLOCK_PARTCMP_ARG "gta4l-emmc-partcmp"
#define GTA4L_EMMC_BLOCK_PARTREAD_ARG "gta4l-emmc-partread"
#define GTA4L_EMMC_BLOCK_DEBLOCK_ARG "gta4l-emmc-deblock"
#define GTA4L_EMMC_BLOCK_BREAKUP_ARG "gta4l-emmc-breakup"
#define GTA4L_EMMC_BLOCK_SWEEP_ARG "gta4l-emmc-sweep"
#define GTA4L_EMMC_BLOCK_CONSUME_ARG "gta4l-emmc-consume"
#define GTA4L_EMMC_BLOCK_WIDTH_ARG "gta4l-emmc-width"
#define GTA4L_EMMC_BLOCK_LIVE_ARG "gta4l-emmc-live"
#define GTA4L_EMMC_BLOCK_SLOW_ARG "gta4l-emmc-slow"

#define GTA4L_EMMC_BLOCK_MODE_OFF 0
#define GTA4L_EMMC_BLOCK_MODE_REPORT 1
#define GTA4L_EMMC_BLOCK_MODE_PUBLISH 2
#define GTA4L_EMMC_BLOCK_MODE_REPORT_CHUNKED 3

/* Report mode is the first rung. Publish-only mode is deferred. Mode 3 is
 * report mode with two-sector CMD18 chunks; mode 1 keeps the CMD17 backend. */
#define GTA4L_EMMC_BLOCK_SELECT_INERT 0
#define GTA4L_EMMC_BLOCK_SELECT_REPORT 1
#define GTA4L_EMMC_BLOCK_SELECT_REPORT_CHUNKED 2
#define GTA4L_EMMC_BLOCK_SELECT_REFUSED (-1)

#define GTA4L_EMMC_BLOCK_PARTOBS_OFF 0
#define GTA4L_EMMC_BLOCK_PARTOBS_ON 1
#define GTA4L_EMMC_BLOCK_PARTOBS_REFUSED (-1)

#define GTA4L_EMMC_BLOCK_PARTCMP_OFF 0
#define GTA4L_EMMC_BLOCK_PARTCMP_ON 1
#define GTA4L_EMMC_BLOCK_PARTCMP_REFUSED (-1)

#define GTA4L_EMMC_BLOCK_PARTREAD_OFF 0
#define GTA4L_EMMC_BLOCK_PARTREAD_ON 1
#define GTA4L_EMMC_BLOCK_PARTREAD_REFUSED (-1)

#define GTA4L_EMMC_BLOCK_DEBLOCK_OFF 0
#define GTA4L_EMMC_BLOCK_DEBLOCK_ON 1
#define GTA4L_EMMC_BLOCK_DEBLOCK_REFUSED (-1)

#define GTA4L_EMMC_BLOCK_BREAKUP_OFF 0
#define GTA4L_EMMC_BLOCK_BREAKUP_ON 1
#define GTA4L_EMMC_BLOCK_BREAKUP_REFUSED (-1)

#define GTA4L_EMMC_BLOCK_SWEEP_OFF 0
#define GTA4L_EMMC_BLOCK_SWEEP_ON 1
#define GTA4L_EMMC_BLOCK_SWEEP_REFUSED (-1)

#define GTA4L_EMMC_BLOCK_CONSUME_OFF 0
#define GTA4L_EMMC_BLOCK_CONSUME_ON 1
#define GTA4L_EMMC_BLOCK_CONSUME_REFUSED (-1)

#define GTA4L_EMMC_BLOCK_WIDTH_OFF 0
#define GTA4L_EMMC_BLOCK_WIDTH_ON 1
#define GTA4L_EMMC_BLOCK_WIDTH_REFUSED (-1)

/* Bounded observation budgets. The media wait is the design's 20 s window;
 * the partition wait is an additional, non-fatal observation. The N8
 * partition-publication observation is opt-in and orthogonal to the read
 * mode: 4 s deadline, 50 ms report-thread sample interval, 250 ms
 * count-unchanged window. The 30 s watchdog in the adapter stays above the
 * 20 s media wait plus the 4 s observation. */
#define GTA4L_EMMC_BLOCK_MEDIA_WAIT_MS 20000u
#define GTA4L_EMMC_BLOCK_MEDIA_STEP_MS 100u
#define GTA4L_EMMC_BLOCK_PART_WAIT_MS 2000u
#define GTA4L_EMMC_BLOCK_PART_OBSERVE_MS 4000u
#define GTA4L_EMMC_BLOCK_PART_OBSERVE_STEP_MS 50u
#define GTA4L_EMMC_BLOCK_PART_STABLE_MS 250u

/* N9.2 exact GPT-to-IOMedia comparator. The read budget covers every GPT
 * read; the snapshot deadline is separate. 20,000 ms media wait + 4,000 ms
 * read budget + one in-flight 1,000 ms read + 2,000 ms snapshot deadline
 * stays below the 30,000 ms watchdog. */
#define GTA4L_EMMC_BLOCK_PARTMAP_DEADLINE_MS 2000u
#define GTA4L_EMMC_BLOCK_PARTMAP_STEP_MS 50u
#define GTA4L_EMMC_BLOCK_PARTMAP_STABLE_MS 250u
#define GTA4L_EMMC_BLOCK_PARTMAP_READ_BUDGET_MS 4000u
#define GTA4L_EMMC_BLOCK_PARTMAP_MAX_SLOTS 128u
#define GTA4L_EMMC_BLOCK_PARTMAP_MAX_MEDIA 128u
/* The GPT comparator keeps its own proven two-block read shape; the core
 * chunk is a transport amortization choice and does not resize the GPT
 * bounce or its scratch array. */
#define GTA4L_EMMC_BLOCK_PARTMAP_CHUNK_BLOCKS 2u
#define GTA4L_EMMC_BLOCK_PARTMAP_ARRAY_BYTES \
	(GTA4L_EMMC_BLOCK_PARTMAP_MAX_SLOTS * 128u)
/* Every comparator read is copied through one page-aligned bounce buffer.
 * A sub-page first segment is truncated to the request block size by
 * IOBlockStorageDriver; a first segment shorter than one block truncates
 * to zero and returns kIOReturnDMAError before the adapter sees it. */
#define GTA4L_EMMC_BLOCK_PARTMAP_DMA_BYTES \
	(GTA4L_EMMC_BLOCK_PARTMAP_CHUNK_BLOCKS * GTA4L_EMMC_BLOCK_BYTES)
#define GTA4L_EMMC_BLOCK_PARTMAP_LINE_BYTES 384u
#define GTA4L_EMMC_BLOCK_PARTMAP_DETAIL_LINE_BYTES 256u
#define GTA4L_EMMC_BLOCK_PARTMAP_WORST_MS \
	(GTA4L_EMMC_BLOCK_MEDIA_WAIT_MS + \
	GTA4L_EMMC_BLOCK_PARTMAP_READ_BUDGET_MS + 1000u + \
	GTA4L_EMMC_BLOCK_PARTMAP_DEADLINE_MS)
#define GTA4L_EMMC_BLOCK_READ_WAIT_MS 5000u

/* N10.1 bounded read-only IOMedia content qualification. Every request is a
 * whole number of 512-byte media blocks and never exceeds the 64-block
 * request limit. The media wait, the read budget, one in-flight 1,000 ms read
 * and the partition stability deadline stay below the 30 s watchdog. */
#define GTA4L_EMMC_BLOCK_PARTREAD_MAX_BLOCKS 64u
#define GTA4L_EMMC_BLOCK_PARTREAD_SECTOR_BYTES 512u
#define GTA4L_EMMC_BLOCK_PARTREAD_MAX_BYTES \
	(GTA4L_EMMC_BLOCK_PARTREAD_MAX_BLOCKS * \
	GTA4L_EMMC_BLOCK_PARTREAD_SECTOR_BYTES)
#define GTA4L_EMMC_BLOCK_PARTREAD_DEADLINE_MS 2000u
#define GTA4L_EMMC_BLOCK_PARTREAD_STEP_MS 50u
#define GTA4L_EMMC_BLOCK_PARTREAD_STABLE_MS 250u
#define GTA4L_EMMC_BLOCK_PARTREAD_READ_BUDGET_MS 4000u
#define GTA4L_EMMC_BLOCK_PARTREAD_WORST_MS \
	(GTA4L_EMMC_BLOCK_MEDIA_WAIT_MS + \
	GTA4L_EMMC_BLOCK_PARTREAD_READ_BUDGET_MS + 1000u + \
	GTA4L_EMMC_BLOCK_PARTREAD_DEADLINE_MS)

/* The standard boot partition of the retained GPT layout. The base and size
 * are layout constants, not identifiers; the expected content digests below
 * bind the test to the retained GPT and pre-flash tail evidence. */
#define GTA4L_EMMC_BLOCK_PARTREAD_BOOT_BASE_BYTES \
	((uint64_t)2255360u * GTA4L_EMMC_BLOCK_PARTREAD_SECTOR_BYTES)
#define GTA4L_EMMC_BLOCK_PARTREAD_BOOT_SIZE_BYTES \
	((uint64_t)196608u * GTA4L_EMMC_BLOCK_PARTREAD_SECTOR_BYTES)

/* The boot-image kernel section begins at page 1 and is pinned by the
 * boot-image gate to the hardware-tested baseline. Both partread kernel
 * ranges lie inside the 1,798,052-byte section. */
#define GTA4L_EMMC_BLOCK_PARTREAD_BOOT_KERNEL_OFFSET 4096u
#define GTA4L_EMMC_BLOCK_PARTREAD_BOOT_KERNEL_MID_OFFSET (1024u * 1024u)

/* N10.4 bounded read-only unaligned IOMedia qualification. Each case is a
 * fixed byte range; the deblocker's aligned span is at most 64 media blocks.
 * The bounce buffer covers the largest requested length and the aligned
 * spans with one page-aligned allocation. The media wait, the read budget,
 * one in-flight 1,000 ms read and the partition deadline stay below the 30 s
 * watchdog. */
#define GTA4L_EMMC_BLOCK_DEBLOCK_MAX_BLOCKS 66u
#define GTA4L_EMMC_BLOCK_DEBLOCK_SECTOR_BYTES 512u
#define GTA4L_EMMC_BLOCK_DEBLOCK_MAX_BYTES \
	(GTA4L_EMMC_BLOCK_DEBLOCK_MAX_BLOCKS * \
	GTA4L_EMMC_BLOCK_DEBLOCK_SECTOR_BYTES)
#define GTA4L_EMMC_BLOCK_DEBLOCK_DEADLINE_MS 2000u
#define GTA4L_EMMC_BLOCK_DEBLOCK_STEP_MS 50u
#define GTA4L_EMMC_BLOCK_DEBLOCK_STABLE_MS 250u
#define GTA4L_EMMC_BLOCK_DEBLOCK_READ_BUDGET_MS 4000u
#define GTA4L_EMMC_BLOCK_DEBLOCK_WORST_MS \
	(GTA4L_EMMC_BLOCK_MEDIA_WAIT_MS + \
	GTA4L_EMMC_BLOCK_DEBLOCK_READ_BUDGET_MS + 1000u + \
	GTA4L_EMMC_BLOCK_DEBLOCK_DEADLINE_MS)
#define GTA4L_EMMC_BLOCK_DEBLOCK_SEGMENTS 3u
#define GTA4L_EMMC_BLOCK_DEBLOCK_LINE_BYTES 384u
#define GTA4L_EMMC_BLOCK_DEBLOCK_DETAIL_LINE_BYTES 256u

/* N10.7 deterministic IOBreaker breakup qualification. The mode-scoped
 * advertisement is 8 read blocks (4,096 bytes) and three segments; the
 * 65,536-byte page-aligned bounce covers the largest requested length and
 * the largest aligned span. The media wait, the 6,000 ms read budget, one
 * in-flight 1,000 ms read and the partition deadline stay below the 30 s
 * watchdog. */
#define GTA4L_EMMC_BLOCK_BREAKUP_MAX_BLOCKS 128u
#define GTA4L_EMMC_BLOCK_BREAKUP_MAX_SUBREQUESTS 16u
#define GTA4L_EMMC_BLOCK_BREAKUP_READ_BLOCKS 8u
#define GTA4L_EMMC_BLOCK_BREAKUP_SECTOR_BYTES 512u
#define GTA4L_EMMC_BLOCK_BREAKUP_MAX_BYTES \
	(GTA4L_EMMC_BLOCK_BREAKUP_MAX_BLOCKS * \
	GTA4L_EMMC_BLOCK_BREAKUP_SECTOR_BYTES)
#define GTA4L_EMMC_BLOCK_BREAKUP_READ_MAX_BYTES \
	(GTA4L_EMMC_BLOCK_BREAKUP_READ_BLOCKS * \
	GTA4L_EMMC_BLOCK_BREAKUP_SECTOR_BYTES)
#define GTA4L_EMMC_BLOCK_BREAKUP_SEGMENTS 3u
#define GTA4L_EMMC_BLOCK_BREAKUP_DEADLINE_MS 2000u
#define GTA4L_EMMC_BLOCK_BREAKUP_STEP_MS 50u
#define GTA4L_EMMC_BLOCK_BREAKUP_STABLE_MS 250u
#define GTA4L_EMMC_BLOCK_BREAKUP_READ_BUDGET_MS 6000u
#define GTA4L_EMMC_BLOCK_BREAKUP_WORST_MS \
	(GTA4L_EMMC_BLOCK_MEDIA_WAIT_MS + \
	GTA4L_EMMC_BLOCK_BREAKUP_READ_BUDGET_MS + 1000u + \
	GTA4L_EMMC_BLOCK_BREAKUP_DEADLINE_MS)
#define GTA4L_EMMC_BLOCK_BREAKUP_LINE_BYTES 448u
#define GTA4L_EMMC_BLOCK_BREAKUP_DETAIL_LINE_BYTES 320u

/* N10.12 bounded aligned read sweep. Six boot-partition cases (two pinned
 * anchors and four runtime-derived windows) under a mode-scoped 8-block /
 * 4,096-byte / one-segment advertisement. Each case is read twice: once by
 * the direct CMD17 reference path under the controller gate and once through
 * the real media path, then compared byte-for-byte. The two 16,384-byte
 * page-aligned buffers are allocated only in sweep mode. The media wait, the
 * discovery deadline, the case-loop budget and one overrunning case stay
 * below the 30 s watchdog. */
#define GTA4L_EMMC_BLOCK_SWEEP_CASES 6u
#define GTA4L_EMMC_BLOCK_SWEEP_RUNTIME_CASES 4u
#define GTA4L_EMMC_BLOCK_SWEEP_ANCHOR_CASES 2u
#define GTA4L_EMMC_BLOCK_SWEEP_MAX_BLOCKS 32u
#define GTA4L_EMMC_BLOCK_SWEEP_READ_BLOCKS 8u
#define GTA4L_EMMC_BLOCK_SWEEP_SECTOR_BYTES 512u
#define GTA4L_EMMC_BLOCK_SWEEP_MAX_BYTES \
	(GTA4L_EMMC_BLOCK_SWEEP_MAX_BLOCKS * \
	GTA4L_EMMC_BLOCK_SWEEP_SECTOR_BYTES)
#define GTA4L_EMMC_BLOCK_SWEEP_READ_MAX_BYTES \
	(GTA4L_EMMC_BLOCK_SWEEP_READ_BLOCKS * \
	GTA4L_EMMC_BLOCK_SWEEP_SECTOR_BYTES)
#define GTA4L_EMMC_BLOCK_SWEEP_SEGMENTS 1u
#define GTA4L_EMMC_BLOCK_SWEEP_READ_BUDGET_MS 4000u
#define GTA4L_EMMC_BLOCK_SWEEP_DEADLINE_MS 2000u
#define GTA4L_EMMC_BLOCK_SWEEP_STEP_MS 50u
#define GTA4L_EMMC_BLOCK_SWEEP_MAX_CASE_MS 1700u
#define GTA4L_EMMC_BLOCK_SWEEP_WORST_MS \
	(GTA4L_EMMC_BLOCK_MEDIA_WAIT_MS + \
	GTA4L_EMMC_BLOCK_SWEEP_DEADLINE_MS + \
	GTA4L_EMMC_BLOCK_SWEEP_READ_BUDGET_MS + \
	GTA4L_EMMC_BLOCK_SWEEP_MAX_CASE_MS)
#define GTA4L_EMMC_BLOCK_SWEEP_LINE_BYTES 384u
#define GTA4L_EMMC_BLOCK_SWEEPREAD_LINE_BYTES 352u
#define GTA4L_EMMC_BLOCK_SWEEP_DERIVE_MULTIPLIER 104729u

/* N10.15 read-only consumer. One fixed BOOT window (offset 0, 1,024 bytes)
 * read by a distinct IOService client under the production 64-block /
 * 32 KiB / one-segment advertisement. The buffer stays the pinned 32 KiB
 * contiguous allocation; the descriptor and request are 1,024 bytes. The
 * per-chunk CMD18/CMD12 bound is 3,000 ms and the discovery deadline is
 * 2,000 ms after the 20,000 ms media wait, for a conditional 25,000 ms
 * against the 30,000 ms watchdog. */
#define GTA4L_EMMC_BLOCK_CONSUME_CASES 1u
#define GTA4L_EMMC_BLOCK_CONSUME_CASE_BLOCKS 2u
#define GTA4L_EMMC_BLOCK_CONSUME_SECTOR_BYTES 512u
#define GTA4L_EMMC_BLOCK_CONSUME_CASE_BYTES \
	(GTA4L_EMMC_BLOCK_CONSUME_CASE_BLOCKS * \
	GTA4L_EMMC_BLOCK_CONSUME_SECTOR_BYTES)
#define GTA4L_EMMC_BLOCK_CONSUME_MAX_BLOCKS 64u
#define GTA4L_EMMC_BLOCK_CONSUME_MAX_BYTES \
	(GTA4L_EMMC_BLOCK_CONSUME_MAX_BLOCKS * \
	GTA4L_EMMC_BLOCK_CONSUME_SECTOR_BYTES)
#define GTA4L_EMMC_BLOCK_CONSUME_BUFFER_BYTES 32768u
#define GTA4L_EMMC_BLOCK_CONSUME_SEGMENTS 1u
#define GTA4L_EMMC_BLOCK_CONSUME_CASE_TAG 1u
#define GTA4L_EMMC_BLOCK_CONSUME_DEADLINE_MS 2000u
#define GTA4L_EMMC_BLOCK_CONSUME_STEP_MS 50u
#define GTA4L_EMMC_BLOCK_CONSUME_READ_MS 3000u
#define GTA4L_EMMC_BLOCK_CONSUME_WORST_MS \
	(GTA4L_EMMC_BLOCK_MEDIA_WAIT_MS + \
	GTA4L_EMMC_BLOCK_CONSUME_DEADLINE_MS + \
	GTA4L_EMMC_BLOCK_CONSUME_READ_MS)
#define GTA4L_EMMC_BLOCK_CONSUME_LINE_BYTES 320u
#define GTA4L_EMMC_BLOCK_CONSUMEREAD_LINE_BYTES 352u
#define GTA4L_EMMC_BLOCK_CONSUMEFAIL_LINE_BYTES 384u
#define GTA4L_EMMC_BLOCK_CONSUME_REPORT_WORST_BYTES 1959u

/* N10.16 opt-in staged 4-bit SDR width publication at the existing
 * 400 kHz. The mode reads one pinned two-block BOOT window at 1-bit,
 * switches the card and host to 4-bit with the verified helper, re-reads
 * the same window, compares it byte-for-byte and reverts to 1-bit with the
 * captured baseline. The clock, chunk shape, DMA/interrupt policy and the
 * production request advertisement are unchanged. The 26,230 ms bound is
 * the audit's conditional success sum: 1-bit EXT_CSD 2,000 + reference
 * read 3,000 + verified switch 6,010 + existing LBA-1 baseline 2,000 +
 * bounded gate 2,000 + 4-bit read 3,000 + verified revert 8,220. A failed
 * switch fails closed at 21,030 ms; the success margin is not a
 * path-condition proof. */
#define GTA4L_EMMC_BLOCK_WIDTH_BITS_4 4u
#define GTA4L_EMMC_BLOCK_WIDTH_CASES 1u
#define GTA4L_EMMC_BLOCK_WIDTH_CASE_BLOCKS 2u
#define GTA4L_EMMC_BLOCK_WIDTH_CASE_BYTES \
	(GTA4L_EMMC_BLOCK_WIDTH_CASE_BLOCKS * \
	GTA4L_EMMC_BLOCK_PARTREAD_SECTOR_BYTES)
#define GTA4L_EMMC_BLOCK_WIDTH_LBA \
	(GTA4L_EMMC_BLOCK_PARTREAD_BOOT_BASE_BYTES / \
	GTA4L_EMMC_BLOCK_PARTREAD_SECTOR_BYTES)
#define GTA4L_EMMC_BLOCK_WIDTH_GATE_MS 2000u
#define GTA4L_EMMC_BLOCK_WIDTH_GATE_STEP_MS 10u
#define GTA4L_EMMC_BLOCK_WIDTH_WORST_MS 26230u
#define GTA4L_EMMC_BLOCK_WIDTH_REPORT_MS 13220u
#define GTA4L_EMMC_BLOCK_WIDTH_LINE_BYTES 513u
#define GTA4L_EMMC_BLOCK_WIDTHREAD_LINE_BYTES 329u
#define GTA4L_EMMC_BLOCK_WIDTHFAIL_LINE_BYTES 127u
/* Exact worst-case sum of the lines the width mode can emit, measured from
 * the formatter with every numeric field at its type maximum and the
 * width-mode structural shape: P5 REPORT 171 + DRV 147 + XFER 223 + MEDIA
 * 123 + WIDTH 513 + WIDTHREAD 329 + PART summary 105 + SNAP 37 + FAIL 115
 * + 9 newlines = 1772. WIDTHREAD is the larger of the two mutually
 * exclusive detail lines (WIDTHFAIL is 127). Width mode returns before
 * media discovery, so no PART detail lines are emitted and the media
 * scalars stay zero; the bound is therefore conservative. */
#define GTA4L_EMMC_BLOCK_WIDTH_REPORT_WORST_BYTES 1772u

/* N10.17 sustained 4-bit published-media read qualification. The mode reads
 * the first eight BOOT blocks (4,096 bytes) at 1-bit through the block core,
 * switches to 4-bit with the verified helper, then issues four fixed
 * two-block tagged IOMedia reads over the same window while 4-bit stays
 * active, compares each slice to its 1-bit reference slice and reverts to
 * 1-bit on every post-switch exit. The report-thread bound is the 8,000 ms
 * media wait + 2,000 ms BOOT deadline + 3,000 ms case budget + one 4,500 ms
 * two-block case + 2,000 ms revert gate + 8,220 ms verified revert =
 * 27,720 ms, leaving 2,280 ms under the 30,000 ms watchdog. */
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_ARG "gta4l-emmc-widthhold"
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_OFF 0
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_ON 1
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_REFUSED (-1)
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_BITS_4 4u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_CASES 4u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BLOCKS 2u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BYTES \
	(GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BLOCKS * \
	GTA4L_EMMC_BLOCK_PARTREAD_SECTOR_BYTES)
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BLOCKS 8u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BYTES \
	(GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BLOCKS * \
	GTA4L_EMMC_BLOCK_PARTREAD_SECTOR_BYTES)
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_LBA \
	(GTA4L_EMMC_BLOCK_PARTREAD_BOOT_BASE_BYTES / \
	GTA4L_EMMC_BLOCK_PARTREAD_SECTOR_BYTES)
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_TAG 1u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_MEDIA_WAIT_MS 8000u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_DEADLINE_MS 2000u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_STEP_MS 50u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_READ_BUDGET_MS 3000u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_GATE_MS 2000u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_GATE_STEP_MS 10u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_WORST_MS 27720u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_LINE_BYTES 922u
#define GTA4L_EMMC_BLOCK_WIDTHHOLDREAD_LINE_BYTES 303u
#define GTA4L_EMMC_BLOCK_WIDTHHOLDFAIL_LINE_BYTES 133u
/* Formatter-exact maxima with every numeric field holding its largest u32 and
 * 16-byte digests filled: WIDTHHOLD 922 (failure shape; the success shape is
 * 913 because failed=0), WIDTHHOLDREAD 303 and WIDTHHOLDFAIL 133. The
 * established base REPORT/DRV/XFER/MEDIA/SNAP/FAIL bound is 838, so the
 * success worst case is 838 + 922 + 303 + two newlines + NUL = 2,066; the
 * failure path replaces the read line with WIDTHHOLDFAIL and totals 1,896.
 * The summary bound uses the larger 922 line so it covers both shapes. */
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_REPORT_WORST_BYTES 2066u

/* N10.24 bounded 4-bit published-media read qualification. This is the same
 * pre-report-revert sequence as widthhold, but it serves two passes of the
 * four two-block offsets under one shared 3,000 ms total case-loop budget and
 * adds a `pub` marker that is 1 only after the media and BOOT partition were
 * published at 4-bit. The token, report prefix and reason namespace are
 * distinct so a widthpub report is never read as a widthhold report.
 *
 * Timing stays the widthhold bound because the second pass adds cases, not
 * budget: 8,000 ms media wait + 2,000 ms BOOT deadline + 3,000 ms shared loop
 * budget + one 4,500 ms in-flight case + 2,000 ms revert gate + 8,220 ms
 * verified revert = 27,720 ms, leaving 2,280 ms under the 30,000 ms watchdog.
 * The pre-watchdog start path is the widthhold sequence: 28,010 ms on
 * success, 36,030 ms if the switch itself fails, and 38,230 ms after any
 * other post-switch pre-report failure with the bounded recovery. */
#define GTA4L_EMMC_BLOCK_WIDTHPUB_ARG "gta4l-emmc-widthpub"
#define GTA4L_EMMC_BLOCK_WIDTHPUB_OFF 0
#define GTA4L_EMMC_BLOCK_WIDTHPUB_ON 1
#define GTA4L_EMMC_BLOCK_WIDTHPUB_REFUSED (-1)
#define GTA4L_EMMC_BLOCK_WIDTHPUB_BITS_4 4u
#define GTA4L_EMMC_BLOCK_WIDTHPUB_PASSES 2u
#define GTA4L_EMMC_BLOCK_WIDTHPUB_CASE_OFFSETS 4u
#define GTA4L_EMMC_BLOCK_WIDTHPUB_CASES \
	(GTA4L_EMMC_BLOCK_WIDTHPUB_PASSES * \
	GTA4L_EMMC_BLOCK_WIDTHPUB_CASE_OFFSETS)
/* Formatter-exact maxima: the shared widthhold summary is 922 bytes; the
 * one-character-shorter WIDTHPUB prefix and the widest ` pub=<u32>` field
 * add 14 bytes, giving 936. The read and failure detail prefixes are one
 * character shorter than their widthhold counterparts: 302 and 132. The base
 * bound is still 838, so the success worst case is
 * 838 + 936 + 302 + two newlines + NUL = 2,079; the failure path totals
 * 1,909 and is covered by the larger summary bound. */
#define GTA4L_EMMC_BLOCK_WIDTHPUB_LINE_BYTES 936u
#define GTA4L_EMMC_BLOCK_WIDTHPUBREAD_LINE_BYTES 302u
#define GTA4L_EMMC_BLOCK_WIDTHPUBFAIL_LINE_BYTES 132u
#define GTA4L_EMMC_BLOCK_WIDTHPUB_REPORT_WORST_BYTES 2079u

/* S1 staged high-speed qualification: 50 MHz timing at 8-bit with a
 * verified 4-bit fallback. The token is accepted only with exactly one
 * gta4l-emmc-block=3 token, the value 1, no duplicate and none of the
 * partition, read, consumer or width instruments selected in the same
 * boot. B1 plumbs the selector; the S1 start path consumes it and arms a
 * 25,000 ms start budget with a separate 9,500 ms combined revert behind
 * it (worst pre-watchdog path 34,500 ms). */
#define GTA4L_EMMC_BLOCK_SPEED_ARG "gta4l-emmc-speed"
#define GTA4L_EMMC_BLOCK_SPEED_OFF 0
#define GTA4L_EMMC_BLOCK_SPEED_ON 1
#define GTA4L_EMMC_BLOCK_SPEED_REFUSED (-1)

/* B2 start-path budgets and geometry. The start budget is armed once after
 * initializeHardware() and cleared on every exit before registerService();
 * the combined width/timing revert after a failure arms its own separate
 * budget. The worst pre-watchdog path is 34,500 ms. */
#define GTA4L_EMMC_BLOCK_SPEED_BUDGET_MS 25000u
#define GTA4L_EMMC_BLOCK_SPEED_RECOVER_MS 9500u
#define GTA4L_EMMC_BLOCK_SPEED_BITS_8 8u
#define GTA4L_EMMC_BLOCK_SPEED_BITS_4 4u
#define GTA4L_EMMC_BLOCK_SPEED_WINDOW_BLOCKS 8u
#define GTA4L_EMMC_BLOCK_SPEED_WINDOW_BYTES \
	(GTA4L_EMMC_BLOCK_SPEED_WINDOW_BLOCKS * GTA4L_EMMC_BLOCK_BYTES)
#define GTA4L_EMMC_BLOCK_SPEED_CLOCK_HZ 50000000u

/* B3 report-path geometry. Two passes over the four fixed two-block offsets
 * reuse the window allocated by the start path. The report thread has its
 * own 2,000 ms shared loop budget so the 9,500 ms combined revert still
 * keeps the worst report path at 28,000 ms. */
#define GTA4L_EMMC_BLOCK_SPEED_PASSES 2u
#define GTA4L_EMMC_BLOCK_SPEED_CASE_OFFSETS 4u
#define GTA4L_EMMC_BLOCK_SPEED_CASE_BLOCKS 2u
#define GTA4L_EMMC_BLOCK_SPEED_CASE_BYTES \
	(GTA4L_EMMC_BLOCK_SPEED_CASE_BLOCKS * GTA4L_EMMC_BLOCK_BYTES)
#define GTA4L_EMMC_BLOCK_SPEED_CASES \
	(GTA4L_EMMC_BLOCK_SPEED_PASSES * \
	GTA4L_EMMC_BLOCK_SPEED_CASE_OFFSETS)
#define GTA4L_EMMC_BLOCK_SPEED_READ_BUDGET_MS 2000u
#define GTA4L_EMMC_BLOCK_SPEED_TAG 0x53504545u

/* One in-flight two-block case: command inhibit 1,000 ms + CMD18 data poll
 * 1,000 ms + secondary drain 500 ms + CMD12 entry 1,000 ms + CMD12
 * completion 1,000 ms. The block adapter's source static_assert ties this
 * value back to the four transport constants. */
#define GTA4L_EMMC_BLOCK_SPEED_CASE_WORST_MS 4500u
/* Report-thread worst case: 8,000 media + 2,000 BOOT + 2,000 shared loop +
 * 4,500 in-flight case + 2,000 gate + 9,500 combined revert = 28,000 ms,
 * leaving 2,000 ms under the 30,000 ms watchdog. */
#define GTA4L_EMMC_BLOCK_SPEED_REPORT_WORST_MS \
	(GTA4L_EMMC_BLOCK_WIDTHHOLD_MEDIA_WAIT_MS + \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_DEADLINE_MS + \
	GTA4L_EMMC_BLOCK_SPEED_READ_BUDGET_MS + \
	GTA4L_EMMC_BLOCK_SPEED_CASE_WORST_MS + \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_GATE_MS + \
	GTA4L_EMMC_BLOCK_SPEED_RECOVER_MS)
#define GTA4L_EMMC_BLOCK_SPEED_REPORT_MARGIN_MS 2000u

/* Formatter-exact bound: the SPEED line is 746 bytes with every numeric
 * field at its widest (31 u32 fields, two u64 ticks, one i32 status, six
 * two/four-byte hex fields at fixed width and two 32-hex digests). The
 * established base REPORT/DRV/XFER/MEDIA/SNAP/FAIL block is 838, so the
 * worst case is 838 + 746 + newline + NUL = 1,586. The SPEEDIO line is
 * 267 bytes with its two u32 and eight u64 fields at their widest
 * (23-byte label plus 244 bytes of key, digits and separator spaces), so
 * the combined S1 report is 1,586 + 267 + newline = 1,854. */
#define GTA4L_EMMC_BLOCK_SPEED_LINE_BYTES 746u
#define GTA4L_EMMC_BLOCK_SPEEDIO_LINE_BYTES 267u
#define GTA4L_EMMC_BLOCK_SPEED_REPORT_WORST_BYTES 1586u
/* Bulk and live modes need only the switch outcome and the combined
 * revert from SPEED: `hs wid verified pub limit seg cap` plus the eight
 * SPEED_REVERT fields. The S1-only qualification fields (hashes, window
 * counters, pre-switch host state) are proven by the speed rung and
 * would push the S4 WINDOWS line off the panic screen. At their widest
 * the fifteen fields make 279 bytes, so 838 + 279 + newline + NUL =
 * 1,119. */
#define GTA4L_EMMC_BLOCK_SPEED_BULK_LINE_BYTES 279u
#define GTA4L_EMMC_BLOCK_SPEED_BULK_REPORT_WORST_BYTES 1119u

/* S2 sustained large-read qualification. The mode reuses the S1 start
 * path and the verified combined revert, then streams the 85,688,320-byte
 * BOOT image region through the partition IOMedia in 64-block (32 KiB)
 * requests, hashes exactly the bytes read and reads 64 aligned plus 16
 * unaligned random windows. The stream loop gets 4,000 ms and the whole
 * read phase an inclusive 4,500 ms transport deadline, checked inside the
 * CMD18 data and drain polls. The stop transmission is still issued after
 * an expiry and keeps its own 2,000 ms command bound; with the 8,000 ms
 * media wait, 2,000 ms BOOT deadline, 2,000 ms stop tail, 2,000 ms revert
 * gate and 9,500 ms combined revert the report thread stays at 28,000 ms,
 * leaving the fixed 2,000 ms under the 30,000 ms watchdog. */
#define GTA4L_EMMC_BLOCK_BULK_ARG "gta4l-emmc-bulk"
#define GTA4L_EMMC_BLOCK_BULK_OFF 0
#define GTA4L_EMMC_BLOCK_BULK_ON 1
#define GTA4L_EMMC_BLOCK_BULK_REFUSED (-1)
#define GTA4L_EMMC_BLOCK_BULK_REGION_BYTES 85688320u
#define GTA4L_EMMC_BLOCK_BULK_CHUNK_BLOCKS GTA4L_EMMC_BLOCK_MAX_BLOCKS
#define GTA4L_EMMC_BLOCK_BULK_CHUNK_BYTES \
	(GTA4L_EMMC_BLOCK_BULK_CHUNK_BLOCKS * GTA4L_EMMC_BLOCK_BYTES)
#define GTA4L_EMMC_BLOCK_BULK_CHUNKS \
	(GTA4L_EMMC_BLOCK_BULK_REGION_BYTES / \
	GTA4L_EMMC_BLOCK_BULK_CHUNK_BYTES)
#define GTA4L_EMMC_BLOCK_BULK_ALIGNED_WINDOWS 64u
#define GTA4L_EMMC_BLOCK_BULK_UNALIGNED_WINDOWS 16u
#define GTA4L_EMMC_BLOCK_BULK_WINDOWS \
	(GTA4L_EMMC_BLOCK_BULK_ALIGNED_WINDOWS + \
	GTA4L_EMMC_BLOCK_BULK_UNALIGNED_WINDOWS)
#define GTA4L_EMMC_BLOCK_BULK_WINDOW_BLOCKS 2u
#define GTA4L_EMMC_BLOCK_BULK_WINDOW_BYTES \
	(GTA4L_EMMC_BLOCK_BULK_WINDOW_BLOCKS * GTA4L_EMMC_BLOCK_BYTES)
#define GTA4L_EMMC_BLOCK_BULK_SEED 0x47544134u
#define GTA4L_EMMC_BLOCK_BULK_TAG 0x42554c4bu
#define GTA4L_EMMC_BLOCK_BULK_STREAM_BUDGET_MS 4000u
#define GTA4L_EMMC_BLOCK_BULK_TOTAL_BUDGET_MS 4500u
#define GTA4L_EMMC_BLOCK_BULK_CMD12_TAIL_MS \
	((GTA4L_EMMC_CMD_TIMEOUT_US + GTA4L_EMMC_CMD_TIMEOUT_US) / 1000u)
#define GTA4L_EMMC_BLOCK_BULK_REPORT_WORST_MS \
	(GTA4L_EMMC_BLOCK_WIDTHHOLD_MEDIA_WAIT_MS + \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_DEADLINE_MS + \
	GTA4L_EMMC_BLOCK_BULK_TOTAL_BUDGET_MS + \
	GTA4L_EMMC_BLOCK_BULK_CMD12_TAIL_MS + \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_GATE_MS + \
	GTA4L_EMMC_BLOCK_SPEED_RECOVER_MS)
#define GTA4L_EMMC_BLOCK_BULK_REPORT_MARGIN_MS 2000u

/* S3 live held-terminal rung. Live reuses the S2 stream, the 80-window set
 * and the DMA sub-mode, then idles 5,000 ms, re-reads the last window and
 * ends in the terminal panic report with held=1 and no card commands. The
 * report-thread bound replaces the 9,500 ms combined revert with the idle
 * and one 4,500 ms re-read case: 8,000 + 2,000 + 4,500 + 2,000 + 2,000 +
 * 5,000 + 4,500 = 28,000 ms, leaving 2,000 ms under the watchdog. Force-slow
 * is live-only, host-tested and never one of the hardware boots: it skips
 * the HS/width switch and the stream, runs the same 80 two-block windows
 * (80 two-block media reads plus 160 single-block CMD17 references) and the
 * 2-block re-read at 1-bit/400 kHz PIO. Its clock-derived 3.599 s bound is
 * capped by the existing 4,500 ms bulk total. */
#define GTA4L_EMMC_BLOCK_LIVE_OFF 0
#define GTA4L_EMMC_BLOCK_LIVE_ON 1
#define GTA4L_EMMC_BLOCK_LIVE_REFUSED (-1)
#define GTA4L_EMMC_BLOCK_SLOW_OFF 0
#define GTA4L_EMMC_BLOCK_SLOW_ON 1
#define GTA4L_EMMC_BLOCK_SLOW_REFUSED (-1)
#define GTA4L_EMMC_BLOCK_LIVE_MODE_HELD 0u
#define GTA4L_EMMC_BLOCK_LIVE_MODE_SLOW 1u
#define GTA4L_EMMC_BLOCK_LIVE_IDLE_MS 5000u
#define GTA4L_EMMC_BLOCK_LIVE_REREAD_BLOCKS 2u
#define GTA4L_EMMC_BLOCK_LIVE_REREAD_MS \
	GTA4L_EMMC_BLOCK_BULK_TOTAL_BUDGET_MS
#define GTA4L_EMMC_BLOCK_LIVE_SLOW_MAX_MS 3599u
#define GTA4L_EMMC_BLOCK_LIVE_REPORT_WORST_MS \
	(GTA4L_EMMC_BLOCK_WIDTHHOLD_MEDIA_WAIT_MS + \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_DEADLINE_MS + \
	GTA4L_EMMC_BLOCK_BULK_TOTAL_BUDGET_MS + \
	GTA4L_EMMC_BLOCK_BULK_CMD12_TAIL_MS + \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_GATE_MS + \
	GTA4L_EMMC_BLOCK_LIVE_IDLE_MS + \
	GTA4L_EMMC_BLOCK_LIVE_REREAD_MS)
#define GTA4L_EMMC_BLOCK_LIVE_REPORT_MARGIN_MS 2000u
#define GTA4L_EMMC_BLOCK_LIVE_RECOVERY_WAIT_MS \
	(GTA4L_EMMC_BLOCK_SPEED_RECOVER_MS + \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_GATE_MS + 500u)
#define GTA4L_EMMC_BLOCK_LIVE_STOP_STEP_MS 10u
#define GTA4L_EMMC_BLOCK_LIVE_STOP_WAIT_MS 1000u
#define GTA4L_EMMC_BLOCK_LIVE_STATE_FAST 0u
#define GTA4L_EMMC_BLOCK_LIVE_STATE_RECOVERING 1u
#define GTA4L_EMMC_BLOCK_LIVE_STATE_DEGRADED 2u
#define GTA4L_EMMC_BLOCK_LIVE_STATE_OFFLINE 3u

/* Formatter-exact bounds. The LIVE line is 367 bytes with the `mode` token
 * at four characters, twelve u32 facts at ten digits, `bytes` at twenty,
 * two 32-hex digests, sixteen `=` signs and fifteen separators. The
 * failure-only LIVEFAIL line is 234 bytes with twelve fields (the
 * duplicated `notified` and `budget` facts are gone; the budget exit is
 * still visible as stage 6), one i32 at eleven digits, twelve `=` signs
 * and eleven separators. LIVE is emitted only on the success path; a live
 * failure emits LIVEFAIL alone. The success combination is the bulk
 * success worst case plus LIVE; the failure combination is the bulk
 * failure worst case (DMADIAG included) plus LIVEFAIL. Both fit the
 * raised 3,584-byte report buffer. */
#define GTA4L_EMMC_BLOCK_LIVE_LINE_BYTES 367u
#define GTA4L_EMMC_BLOCK_LIVEFAIL_LINE_BYTES 234u
#define GTA4L_EMMC_BLOCK_BULK_SUCCESS_WORST_BYTES 2251u
#define GTA4L_EMMC_BLOCK_LIVE_SUCCESS_WORST_BYTES \
	(GTA4L_EMMC_BLOCK_BULK_SUCCESS_WORST_BYTES + \
	GTA4L_EMMC_BLOCK_LIVE_LINE_BYTES + 1u)
#define GTA4L_EMMC_BLOCK_LIVE_FAILURE_WORST_BYTES \
	(GTA4L_EMMC_BLOCK_BULK_REPORT_WORST_BYTES + \
	GTA4L_EMMC_BLOCK_LIVEFAIL_LINE_BYTES + 1u)

/* S4 windows line. It carries the manifest verdict and image size, the
 * 16-byte header digest prefix, the two 128-byte entries' names, offsets,
 * sizes and first/last 1 MiB digest prefixes, and the APFS container,
 * OS volume and SystemOS volume UUIDs. It also carries the userdata
 * partition match count and the discovery wait (pmc/pwait) on every
 * verdict. The formatter maximum is 767 bytes at the type maxima; the S4
 * report adds it to the base, the compact SPEED and SPEEDIO lines (2,155
 * bytes at their type maxima). */
#define GTA4L_EMMC_BLOCK_WINDOWS_LINE_BYTES 773u
#define GTA4L_EMMC_BLOCK_WINDOWS_REPORT_WORST_BYTES 2570u

/* B10.2 read-only SMMUv2/MMU-500 gate. The gate maps only the 4 KiB GR0
 * page at the DT `apps_smmu` base (sm6115.dtsi iommu@c600000), reads sCR0
 * and ID0, scans every valid SMR for the SDHC stream 0x00c0 and reads the
 * matching S2CR. It never writes an SMMU register. CLIENTPD=1 or a bypass
 * S2CR (or no match with USFCFG=0) allows DMA; a fault S2CR (or no match
 * with USFCFG=1) and a translate S2CR are skip reasons. Register offsets
 * and fields follow the pinned arm-smmu.h and Mu-Silicium SmmuV2.h. */
#define GTA4L_EMMC_BLOCK_SMMU_REG_SCR0 0x0000u
#define GTA4L_EMMC_BLOCK_SMMU_REG_ID0 0x0020u
#define GTA4L_EMMC_BLOCK_SMMU_REG_ID1 0x0024u
#define GTA4L_EMMC_BLOCK_SMMU_REG_ID2 0x0028u
#define GTA4L_EMMC_BLOCK_SMMU_REG_GFSR 0x0048u
#define GTA4L_EMMC_BLOCK_SMMU_REG_GFSYNR0 0x0050u
#define GTA4L_EMMC_BLOCK_SMMU_REG_SMR(index) \
	(0x0800u + ((index) << 2))
#define GTA4L_EMMC_BLOCK_SMMU_REG_S2CR(index) \
	(0x0c00u + ((index) << 2))
#define GTA4L_EMMC_BLOCK_SMMU_SCR0_CLIENTPD (1u << 0)
#define GTA4L_EMMC_BLOCK_SMMU_SCR0_USFCFG (1u << 10)
#define GTA4L_EMMC_BLOCK_SMMU_ID0_NUMSMRG_MASK 0xffu
#define GTA4L_EMMC_BLOCK_SMMU_ID1_PAGESIZE (1u << 31)
#define GTA4L_EMMC_BLOCK_SMMU_ID1_NUMPAGENDXB_SHIFT 28
#define GTA4L_EMMC_BLOCK_SMMU_ID1_NUMPAGENDXB_MASK 0x7u
#define GTA4L_EMMC_BLOCK_SMMU_ID1_NUMCB_MASK 0xffu
#define GTA4L_EMMC_BLOCK_SMMU_SMR_VALID (1u << 31)
#define GTA4L_EMMC_BLOCK_SMMU_SMR_ID_MASK 0xffffu
#define GTA4L_EMMC_BLOCK_SMMU_SMR_MASK_SHIFT 16
#define GTA4L_EMMC_BLOCK_SMMU_S2CR_CBNDX_MASK 0xffu
#define GTA4L_EMMC_BLOCK_SMMU_S2CR_TYPE_SHIFT 16
#define GTA4L_EMMC_BLOCK_SMMU_S2CR_TYPE_MASK 0x3u
#define GTA4L_EMMC_BLOCK_SMMU_TYPE_TRANSLATE 0u
#define GTA4L_EMMC_BLOCK_SMMU_TYPE_BYPASS 1u
#define GTA4L_EMMC_BLOCK_SMMU_TYPE_FAULT 2u
#define GTA4L_EMMC_BLOCK_SMMU_CBAR_TYPE_SHIFT 16
#define GTA4L_EMMC_BLOCK_SMMU_CBAR_TYPE_MASK 0x3u
#define GTA4L_EMMC_BLOCK_SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS 1u
#define GTA4L_EMMC_BLOCK_SMMU_CB_SCTLR 0x0000u
#define GTA4L_EMMC_BLOCK_SMMU_CB_TCR2 0x0010u
#define GTA4L_EMMC_BLOCK_SMMU_CB_TTBR0 0x0020u
#define GTA4L_EMMC_BLOCK_SMMU_CB_TCR 0x0030u
#define GTA4L_EMMC_BLOCK_SMMU_CB_MAIR0 0x0038u
#define GTA4L_EMMC_BLOCK_SMMU_CB_FSR 0x0058u
/* CB FSR fields, pinned to the mainline arm-smmu.h FSR definitions:
 * FORMAT is descriptor metadata in bits [10:9] and is not a fault. FAULT
 * is MULTI|SS|UUT|EF|PF|TF|IGN (AFF|ASF|TLBMCF|TLBLKF), 0xc00001fe.
 * The gta4l hardware leaves FORMAT=2 (0x400) with no fault bit set. */
#define GTA4L_EMMC_BLOCK_SMMU_FSR_FORMAT 0x00000600u
#define GTA4L_EMMC_BLOCK_SMMU_FSR_FAULT 0xc00001feu
#define GTA4L_EMMC_BLOCK_SMMU_CB_FAR 0x0060u
#define GTA4L_EMMC_BLOCK_SMMU_CB_FSYNR0 0x0068u
#define GTA4L_EMMC_BLOCK_SMMU_SCTLR_M (1u << 0)
#define GTA4L_EMMC_BLOCK_SMMU_STREAM_ID 0x00c0u
/* The hypervisor-safe stream-match scan limit; mainline Qualcomm limits to
 * 128 groups when the implementation reports more. */
#define GTA4L_EMMC_BLOCK_SMMU_MAX_STREAMS 128u

/* B10.3 polled 32-bit ADMA2 sub-mode of bulk. The token is valid only with
 * gta4l-emmc-block=3 gta4l-emmc-bulk=1 and no other selector. The fixed
 * comparison window covers the first, middle and last full 64-block chunk
 * plus the first unaligned two-block window; only after all four match does
 * the stream run by DMA. */
#define GTA4L_EMMC_BLOCK_DMA_ARG "gta4l-emmc-dma"
#define GTA4L_EMMC_BLOCK_DMA_OFF 0
#define GTA4L_EMMC_BLOCK_DMA_ON 1
#define GTA4L_EMMC_BLOCK_DMA_REFUSED (-1)
#define GTA4L_EMMC_BLOCK_DMA_MODE_ADMA2_32 1u
#define GTA4L_EMMC_BLOCK_DMA_COMPARE_CASES 4u
#define GTA4L_EMMC_BLOCK_DMA_STREAM_BUDGET_MS 12000u
#define GTA4L_EMMC_BLOCK_DMA_TOTAL_BUDGET_MS 14000u
#define GTA4L_EMMC_BLOCK_DMA_TABLE_BYTES 4096u
#define GTA4L_EMMC_BLOCK_DMA_MAX_ENTRY_BYTES 32768u
#define GTA4L_EMMC_BLOCK_DMA_STAGE_NONE 0u
#define GTA4L_EMMC_BLOCK_DMA_STAGE_ALLOC 1u
#define GTA4L_EMMC_BLOCK_DMA_STAGE_TABLE 2u
#define GTA4L_EMMC_BLOCK_DMA_STAGE_COMPARE 3u
#define GTA4L_EMMC_BLOCK_DMA_STAGE_READ 4u
#define GTA4L_EMMC_BLOCK_DMA_STAGE_SHORT 5u
#define GTA4L_EMMC_BLOCK_DMA_STAGE_BUDGET 6u
#define GTA4L_EMMC_BLOCK_DMA_STAGE_CANARY 7u
#define GTA4L_EMMC_BLOCK_DMA_STAGE_WINDOW 8u
#define GTA4L_EMMC_BLOCK_DMA_STAGE_SHAPE 9u
#define GTA4L_EMMC_BLOCK_DMA_STAGE_SMMU 10u
#define GTA4L_EMMC_BLOCK_DMA_STAGE_CACHE 11u
#define GTA4L_EMMC_BLOCK_DMA_CACHE_TABLE_STORE 0x1u
#define GTA4L_EMMC_BLOCK_DMA_CACHE_BUFFER_STORE 0x2u
#define GTA4L_EMMC_BLOCK_DMA_CACHE_BUFFER_FLUSH 0x4u
#define GTA4L_EMMC_BLOCK_ADMA_DESC_VALID 0x0001u
#define GTA4L_EMMC_BLOCK_ADMA_DESC_END 0x0002u
#define GTA4L_EMMC_BLOCK_ADMA_DESC_ACT_TRAN 0x0020u

#define GTA4L_EMMC_BLOCK_SMMU_STAGE_NONE 0u
#define GTA4L_EMMC_BLOCK_SMMU_STAGE_PRE 1u
#define GTA4L_EMMC_BLOCK_SMMU_STAGE_READ 2u
#define GTA4L_EMMC_BLOCK_SMMU_STAGE_DONE 3u
#define GTA4L_EMMC_BLOCK_SMMU_STAGE_GR1_PRE 4u
#define GTA4L_EMMC_BLOCK_SMMU_STAGE_CB_PRE 5u

#define GTA4L_EMMC_BLOCK_SMMU_DECISION_NONE 0u
#define GTA4L_EMMC_BLOCK_SMMU_DECISION_BYPASS 1u
#define GTA4L_EMMC_BLOCK_SMMU_DECISION_FAULT 2u
#define GTA4L_EMMC_BLOCK_SMMU_DECISION_TRANSLATE 3u
#define GTA4L_EMMC_BLOCK_SMMU_DECISION_MAP_FAIL 4u
#define GTA4L_EMMC_BLOCK_SMMU_DECISION_LAYOUT 5u
#define GTA4L_EMMC_BLOCK_SMMU_DECISION_CONFLICT 6u
#define GTA4L_EMMC_BLOCK_SMMU_DECISION_CB_FAULT 7u
#define GTA4L_EMMC_BLOCK_SMMU_DECISION_CB_TYPE 8u
#define GTA4L_EMMC_BLOCK_SMMU_DECISION_TRANSLATE_LIVE 9u
#define GTA4L_EMMC_BLOCK_SMMU_DECISION_CB_OFF 10u

/* Formatter-exact bound: the verdict-only SMMU line keeps the stage and
 * the decision token, so it is 52 bytes at the longest `translate-live`
 * decision and a ten-digit stage. The register census was recorded in
 * the B10.5/B10.13 evidence and is no longer a per-boot verdict input. */
#define GTA4L_EMMC_BLOCK_SMMU_LINE_BYTES 52u
/* The SMMUCB census is diagnostic-only after B10.13. It is emitted only
 * when the pre-DMA decision is not one of the two clean outcomes or when
 * a post-DMA fault was observed, and keeps the seven decision registers:
 * valid/match at two hex digits, CBAR/SCTLR/FSR and the post-DMA FSR
 * pair at eight. The worst line is 102 bytes. */
#define GTA4L_EMMC_BLOCK_SMMUCB_LINE_BYTES 102u

/* Bulk-only failure stages. The stream and window reads share the S1
 * transport; the stage names the first bulk failure, not the S1 start
 * path. */
#define GTA4L_EMMC_BLOCK_BULK_STAGE_NONE 0u
#define GTA4L_EMMC_BLOCK_BULK_STAGE_ALLOC 1u
#define GTA4L_EMMC_BLOCK_BULK_STAGE_DESC 2u
#define GTA4L_EMMC_BLOCK_BULK_STAGE_READ 3u
#define GTA4L_EMMC_BLOCK_BULK_STAGE_SHORT 4u
#define GTA4L_EMMC_BLOCK_BULK_STAGE_WINDOW 5u
#define GTA4L_EMMC_BLOCK_BULK_STAGE_BUDGET 6u
#define GTA4L_EMMC_BLOCK_BULK_STAGE_CANCEL 7u
#define GTA4L_EMMC_BLOCK_BULK_STAGE_MEDIA 8u
#define GTA4L_EMMC_BLOCK_BULK_STAGE_PART 9u
#define GTA4L_EMMC_BLOCK_BULK_STAGE_OPEN 10u
#define GTA4L_EMMC_BLOCK_BULK_STAGE_SHAPE 11u
#define GTA4L_EMMC_BLOCK_BULK_STAGE_DMA 12u
#define GTA4L_EMMC_BLOCK_BULK_STAGE_SMMU 13u

/* Formatter-exact bounds: the BULK line is 249 bytes with its eleven
 * fields at their widest (seven u32 at ten digits, two u64 at twenty, one
 * u32 hex at eight, one 32-hex digest and ten separator spaces); the
 * failure-only BULKFAIL line is 113 bytes with five fields at their
 * widest (four u32 at ten digits, one i32 at eleven and four separators).
 * The duplicated `bytes`/`chunks`/`woffset` facts are already on BULK and
 * are no longer repeated. BULKIO (the MMIO/SHA counters and register
 * readbacks) is diagnostic-only after B10.13 and is no longer emitted.
 * The bulk SPEED worst case is 1,119 bytes; adding the SPEEDIO, BULK,
 * SMMU, SMMUCB, DMA and optional BULKFAIL lines gives 2,470 bytes. The
 * DMA line adds the stack-path `req`/`blk` counters to the 308-byte
 * transport line and carries the longest `translate-live` decision, so
 * its bound is 343 bytes. The failure-only
 * DMADIAG line is 218 bytes: the prefix, six 8-hex physical/status words,
 * a 3-hex entry count, a 4-hex descriptor-byte count, a 2-hex cache mask,
 * 2/4-hex Host Control readbacks and four 16-hex table words; with its
 * separator the worst case is 2,470 bytes. The S3 LIVE line and separator
 * add 368 bytes to the success shape (2,619) and the LIVEFAIL line and
 * separator add 235 bytes to the failure shape (2,705), so both live
 * shapes fit the raised 3,584-byte buffer. */
#define GTA4L_EMMC_BLOCK_BULK_LINE_BYTES 249u
#define GTA4L_EMMC_BLOCK_BULKFAIL_LINE_BYTES 113u
#define GTA4L_EMMC_BLOCK_DMA_LINE_BYTES 343u
#define GTA4L_EMMC_BLOCK_DMADIAG_LINE_BYTES 218u
#define GTA4L_EMMC_BLOCK_BULK_REPORT_WORST_BYTES 2470u

/* Start-path failure stages, in execution order. A failure latch keeps the
 * first stage so a later cleanup failure cannot mask it. */
#define GTA4L_EMMC_BLOCK_SPEED_STAGE_NONE 0u
#define GTA4L_EMMC_BLOCK_SPEED_STAGE_ALLOC 1u
#define GTA4L_EMMC_BLOCK_SPEED_STAGE_BASELINE 2u
#define GTA4L_EMMC_BLOCK_SPEED_STAGE_HS 3u
#define GTA4L_EMMC_BLOCK_SPEED_STAGE_WIDTH 4u
#define GTA4L_EMMC_BLOCK_SPEED_STAGE_FALLBACK 5u
#define GTA4L_EMMC_BLOCK_SPEED_STAGE_BASE 6u
#define GTA4L_EMMC_BLOCK_SPEED_STAGE_ADVERT 7u
#define GTA4L_EMMC_BLOCK_SPEED_STAGE_GATE 8u
#define GTA4L_EMMC_BLOCK_SPEED_STAGE_REVERT 9u
#define GTA4L_EMMC_BLOCK_SPEED_STAGE_THREAD 10u
/* Report-path stages continue the same first-failure latch. */
#define GTA4L_EMMC_BLOCK_SPEED_STAGE_MEDIA 11u
#define GTA4L_EMMC_BLOCK_SPEED_STAGE_PART 12u
#define GTA4L_EMMC_BLOCK_SPEED_STAGE_DESC 13u
#define GTA4L_EMMC_BLOCK_SPEED_STAGE_OPEN 14u
#define GTA4L_EMMC_BLOCK_SPEED_STAGE_READ 15u
#define GTA4L_EMMC_BLOCK_SPEED_STAGE_SHORT 16u
#define GTA4L_EMMC_BLOCK_SPEED_STAGE_FOREIGN 17u
#define GTA4L_EMMC_BLOCK_SPEED_STAGE_ORDER 18u
#define GTA4L_EMMC_BLOCK_SPEED_STAGE_CANCEL 19u
#define GTA4L_EMMC_BLOCK_SPEED_STAGE_BUDGET 20u
#define GTA4L_EMMC_BLOCK_SPEED_STAGE_MATCH 21u
#define GTA4L_EMMC_BLOCK_SPEED_STAGE_ALLOCBUF 22u
/* An unexpected widthhold reason must stay visible instead of being
 * reported as a data read failure. */
#define GTA4L_EMMC_BLOCK_SPEED_STAGE_UNKNOWN 23u

/* Panic-screen capacity. xnu-panic-screen.c draws with SCALE 3: a glyph
 * cell is 6*SCALE = 18 px and a text line is 14*SCALE = 42 px. The gta4l
 * framebuffer is 1200x2000 (the 66-column wraps in every owner transcript
 * pin the width), so a line wraps after 1200/18 = 66 characters and the
 * first text row starts at h/8 + 8 = 258 px. Rows that can start are
 * 258..1958 in 42-px steps: (1958 - 258)/42 + 1 = 41. The renderer also
 * appends the panic's ` @file:line` suffix (1 row), up to 24 frame
 * addresses (6 + 24*17 = 414 characters, 7 rows) and the pages/free pair
 * (2 rows), so a report body may use 41 - 10 = 31 rows. The gate in
 * adapter_harness.cpp renders every rung's widest report and fails if the
 * wrapped rows exceed this budget. The S4 WINDOWS line must additionally
 * fit the two-row headroom without pushing a verdict row off screen. */
#define GTA4L_EMMC_BLOCK_SCREEN_COLUMNS 66u
#define GTA4L_EMMC_BLOCK_SCREEN_ROWS 41u
#define GTA4L_EMMC_BLOCK_SCREEN_PANIC_ROWS 10u
#define GTA4L_EMMC_BLOCK_SCREEN_REPORT_ROWS \
	(GTA4L_EMMC_BLOCK_SCREEN_ROWS - GTA4L_EMMC_BLOCK_SCREEN_PANIC_ROWS)
#define GTA4L_EMMC_BLOCK_SCREEN_HEADROOM_ROWS 2u

#define GTA4L_EMMC_BLOCK_REPORT_BYTES 3584u
#define GTA4L_EMMC_BLOCK_REPORT_LBA 1u
#define GTA4L_EMMC_BLOCK_PART_REPORT 3u
#define GTA4L_EMMC_BLOCK_QUAL_LBA 2u
#define GTA4L_EMMC_BLOCK_QUAL_REF_BLOCKS 3u
#define GTA4L_EMMC_BLOCK_QUAL_TWO_BLOCKS 2u
#define GTA4L_EMMC_BLOCK_QUAL_THREE_BLOCKS 3u
#define GTA4L_EMMC_BLOCK_QUAL_BYTES \
	(GTA4L_EMMC_BLOCK_QUAL_REF_BLOCKS * GTA4L_EMMC_BLOCK_BYTES)

#define GTA4L_EMMC_BLOCK_DIRECTION_READ 0u
#define GTA4L_EMMC_BLOCK_DIRECTION_WRITE 1u
#define GTA4L_EMMC_BLOCK_DIRECTION_INVALID 2u

enum gta4l_emmc_block_request_result {
	GTA4L_EMMC_BLOCK_REQUEST_OK = 0,
	GTA4L_EMMC_BLOCK_REQUEST_BAD_ARGUMENT = 1,
	GTA4L_EMMC_BLOCK_REQUEST_NOT_WRITABLE = 2,
	GTA4L_EMMC_BLOCK_REQUEST_NO_MEDIA = 3,
	GTA4L_EMMC_BLOCK_REQUEST_TOO_LARGE = 4
};

struct gta4l_emmc_block_part {
	uint64_t base;
	uint64_t size;
	const char *content;
};

/* S4 windows rung: the SHNGROOT manifest at the userdata partition start.
 * The header is one 4096-byte block: magic at 0, version at 8, count at 12,
 * image_bytes at 16, then 128-byte entries {name[32] at 0, offset at 32,
 * size at 40, block_size at 48, flags at 52, sha256[32] at 56, 40 reserved
 * bytes at 88}; bytes 4064..4095 hold the SHA-256 of bytes 0..4063.
 * Windows are 1 MiB aligned, contained in image_bytes and never overlap;
 * the manifest reserves the first 1 MiB. */
#define GTA4L_EMMC_BLOCK_WINDOWS_ARG "gta4l-emmc-windows"
#define GTA4L_EMMC_BLOCK_WINDOWS_OFF 0
#define GTA4L_EMMC_BLOCK_WINDOWS_ON 1
#define GTA4L_EMMC_BLOCK_WINDOWS_REFUSED (-1)
#define GTA4L_EMMC_BLOCK_WINDOWS_MAX 2u
#define GTA4L_EMMC_BLOCK_WINDOWS_OBJECT_MAX 4u
#define GTA4L_EMMC_BLOCK_WINDOWS_ENTRY_MAX \
	(GTA4L_EMMC_BLOCK_WINDOWS_MAX + GTA4L_EMMC_BLOCK_WINDOWS_OBJECT_MAX)
#define GTA4L_EMMC_BLOCK_WINDOWS_MANIFEST_BYTES 4096u
#define GTA4L_EMMC_BLOCK_WINDOWS_ENTRY_BYTES 128u
#define GTA4L_EMMC_BLOCK_WINDOWS_ENTRY_BASE 24u
#define GTA4L_EMMC_BLOCK_WINDOWS_NAME_BYTES 32u
#define GTA4L_EMMC_BLOCK_WINDOWS_MAGIC "SHNGROOT"
#define GTA4L_EMMC_BLOCK_WINDOWS_VERSION 1u
#define GTA4L_EMMC_BLOCK_WINDOWS_VERSION_TWO 2u
#define GTA4L_EMMC_BLOCK_WINDOWS_BLOCK_SIZE 512u
#define GTA4L_EMMC_BLOCK_WINDOWS_FLAG_READ_ONLY 1u
#define GTA4L_EMMC_BLOCK_WINDOWS_OBJECT_BLOCK_SIZE 4096u
#define GTA4L_EMMC_BLOCK_WINDOWS_OBJECT_FLAGS 3u
#define GTA4L_EMMC_BLOCK_WINDOWS_ALIGN_BYTES (1u << 20)
#define GTA4L_EMMC_BLOCK_WINDOWS_IMAGE_ALIGN_BYTES 4096u
#define GTA4L_EMMC_BLOCK_WINDOWS_DIGEST_BASE 4064u
#define GTA4L_EMMC_BLOCK_WINDOWS_SHA256_BYTES 32u
#define GTA4L_EMMC_BLOCK_WINDOWS_UUID_BYTES 16u
#define GTA4L_EMMC_BLOCK_WINDOWS_UUID_TEXT_BYTES 37u
/* Canonical APFS volume UUIDs for the two S4 windows, uppercase hyphenated
 * exactly as published in the IOMedia `UUID` property. Their provenance is
 * the UniXNU userdata profile and the S5 SystemOS mount patch; these are
 * S4-only identity diagnostics, not signed policy. */
#ifndef GTA4L_EMMC_BLOCK_WINDOWS_OS_UUID
#define GTA4L_EMMC_BLOCK_WINDOWS_OS_UUID \
	"04769D26-2CA0-4825-B443-E2E5F88300F2"
#endif
#ifndef GTA4L_EMMC_BLOCK_WINDOWS_SYSTEMOS_UUID
#define GTA4L_EMMC_BLOCK_WINDOWS_SYSTEMOS_UUID \
	"8846FE78-2910-4297-AF97-D59BB6F8FC16"
#endif
/* Bound for the provider-chain walk from a volume IOMedia to its window
 * driver. The observed chain is volume, container, scheme, whole media and
 * driver; a longer or incomplete chain fails closed. */
#define GTA4L_EMMC_BLOCK_WINDOWS_ANCESTRY_DEPTH 16u
#define GTA4L_EMMC_BLOCK_WINDOWS_REASON_NONE 0u
#define GTA4L_EMMC_BLOCK_WINDOWS_REASON_LENGTH 1u
#define GTA4L_EMMC_BLOCK_WINDOWS_REASON_MAGIC 2u
#define GTA4L_EMMC_BLOCK_WINDOWS_REASON_VERSION 3u
#define GTA4L_EMMC_BLOCK_WINDOWS_REASON_COUNT 4u
#define GTA4L_EMMC_BLOCK_WINDOWS_REASON_IMAGE 5u
#define GTA4L_EMMC_BLOCK_WINDOWS_REASON_HEADER_DIGEST 6u
#define GTA4L_EMMC_BLOCK_WINDOWS_REASON_NAME 7u
#define GTA4L_EMMC_BLOCK_WINDOWS_REASON_OFFSET 8u
#define GTA4L_EMMC_BLOCK_WINDOWS_REASON_SIZE 9u
#define GTA4L_EMMC_BLOCK_WINDOWS_REASON_BLOCK_SIZE 10u
#define GTA4L_EMMC_BLOCK_WINDOWS_REASON_FLAGS 11u
#define GTA4L_EMMC_BLOCK_WINDOWS_REASON_RESERVED 12u
#define GTA4L_EMMC_BLOCK_WINDOWS_REASON_OVERLAP 13u
#define GTA4L_EMMC_BLOCK_WINDOWS_REASON_DUPLICATE 14u
#define GTA4L_EMMC_BLOCK_WINDOWS_REASON_MEDIA 15u
#define GTA4L_EMMC_BLOCK_WINDOWS_REASON_READ 16u
#define GTA4L_EMMC_BLOCK_WINDOWS_HEADER_BYTES (1u << 20)
#define GTA4L_EMMC_BLOCK_WINDOWS_CHUNK_BYTES \
	GTA4L_EMMC_BLOCK_BULK_CHUNK_BYTES
/* The window edges are 4 MiB (four 1 MiB edges per two-window image plus
 * the APFS chunk), read in 32 KiB chunks by the PIO path measured at about
 * 2.4 MB/s: 129 chunks need about 1.75 s. 4000 ms keeps a 2.3x margin and
 * the whole rung at 20000 ms under the 30 s watchdog. */
#define GTA4L_EMMC_BLOCK_WINDOWS_READ_BUDGET_MS 4000u
#define GTA4L_EMMC_BLOCK_WINDOWS_REPORT_MARGIN_MS 2000u
#define GTA4L_EMMC_BLOCK_WINDOWS_REASON_CANCEL 17u
#define GTA4L_EMMC_BLOCK_WINDOWS_REASON_BUDGET 18u
#define GTA4L_EMMC_BLOCK_WINDOWS_REASON_OPEN 19u
#define GTA4L_EMMC_BLOCK_WINDOWS_REASON_DMA 20u
/* S4 publication. The manifest can be valid while a window cannot be
 * started or its APFS volume does not appear; `windows_publish_error`
 * carries that separate verdict. */
#define GTA4L_EMMC_BLOCK_WINDOWS_PUBLISH_NONE 0u
#define GTA4L_EMMC_BLOCK_WINDOWS_PUBLISH_PLAN 1u
#define GTA4L_EMMC_BLOCK_WINDOWS_PUBLISH_PREPARE 2u
#define GTA4L_EMMC_BLOCK_WINDOWS_PUBLISH_START 3u
#define GTA4L_EMMC_BLOCK_WINDOWS_PUBLISH_MEDIA 4u
#define GTA4L_EMMC_BLOCK_WINDOWS_PUBLISH_VERIFY 5u

/* Window-media publication stage bits for `wdiag`. The wait ORs the
 * stages seen on every poll so a timeout separates "no IOMedia above the
 * window" (0) from "media appeared but no expected UUID" (1), "expected
 * UUID media but no APFS ancestor" (3, diagnostic only), "APFS
 * container/media but no expected volume" (7), "expected UUID seen under
 * the window but a same-UUID object also exists elsewhere" (3|16) and
 * "accepted volume" (15). */
#define GTA4L_EMMC_BLOCK_WINDOWS_DIAG_MEDIA 0x1u
#define GTA4L_EMMC_BLOCK_WINDOWS_DIAG_UUID 0x2u
#define GTA4L_EMMC_BLOCK_WINDOWS_DIAG_APFS 0x4u
#define GTA4L_EMMC_BLOCK_WINDOWS_DIAG_ACCEPT 0x8u
#define GTA4L_EMMC_BLOCK_WINDOWS_DIAG_DUPLICATE 0x10u
#define GTA4L_EMMC_BLOCK_WINDOWS_PHASE_NONE 0u
#define GTA4L_EMMC_BLOCK_WINDOWS_PHASE_PLAN 1u
#define GTA4L_EMMC_BLOCK_WINDOWS_PHASE_PREPARE 2u
#define GTA4L_EMMC_BLOCK_WINDOWS_PHASE_START 3u
#define GTA4L_EMMC_BLOCK_WINDOWS_PHASE_MEDIA 4u
#define GTA4L_EMMC_BLOCK_WINDOWS_PHASE_COMPLETE 5u
#define GTA4L_EMMC_BLOCK_WINDOWS_MEDIA_WAIT_MS 2000u
#define GTA4L_EMMC_BLOCK_WINDOWS_MEDIA_POLL_MS 100u
/* Userdata discovery. The block storage driver publishes the whole media
 * and the GUID scheme publishes the partitions asynchronously after this
 * driver's start. The S4b rung therefore waits with the same bounded
 * budget as the bulk rung's discovery: 8,000 ms for the whole media and
 * a further 2,000 ms for the userdata partition, in 50 ms polls. */
#define GTA4L_EMMC_BLOCK_WINDOWS_WHOLE_WAIT_MS 8000u
#define GTA4L_EMMC_BLOCK_WINDOWS_PART_WAIT_MS 2000u
#define GTA4L_EMMC_BLOCK_WINDOWS_PART_STEP_MS 50u

/* S5z37 follow-up: the verified-read run cache is opt-in. On the device the
 * cache made the window read slower (S5z37: first frame 349 -> 372 s, io
 * 207 -> 250 s), so the S5z36 per-group read is the default and
 * `gta4l-emmc-runcache=1` selects the four-slot run cache. A payload-only
 * A/B can flip the argument without rebuilding the kernel. */
#define GTA4L_EMMC_BLOCK_RUNCACHE_ARG "gta4l-emmc-runcache"
#define GTA4L_EMMC_BLOCK_RUNCACHE_OFF 0
#define GTA4L_EMMC_BLOCK_RUNCACHE_ON 1
/* Phase 5.2: `gta4l-emmc-irq=1` attaches the SDHC hc_irq after card init and
 * lets the ADMA2 data loops sleep on it instead of polling every 10 us. Any
 * other value, or a failed attach, keeps the polled path unchanged. */
#define GTA4L_EMMC_BLOCK_IRQ_ARG "gta4l-emmc-irq"
/* With gta4l-log=1, the log thread prints the interrupt counters every this
 * many 1 s ticks during the first 300 s. */
#define GTA4L_EMMC_BLOCK_IRQ_LOG_TICKS 30u

/* S5c verified-root rung. `gta4l-emmc-verify=1` requires the windows rung
 * and a version-2 manifest with the two table objects. The embedded policy
 * header and signature come from the generated
 * Gta4lEmmcBlockPolicies.h; the tables stay in userdata because they do not
 * fit the kernel or BOOT. `verify` selects the VERIFY line. */
#define GTA4L_EMMC_BLOCK_VERIFY_ARG "gta4l-emmc-verify"
#define GTA4L_EMMC_BLOCK_ROOT_ARG "gta4l-emmc-root"
#define GTA4L_EMMC_BLOCK_ROOT_OFF 0
#define GTA4L_EMMC_BLOCK_ROOT_ON 1
#define GTA4L_EMMC_BLOCK_ROOT_REFUSED (-1)
/* A lifetime root read failure panics only while the root mount is still
 * being established: before native_verified_block_root_authorized() has
 * accepted the volume and inside this bounded window after publication. */
#define GTA4L_EMMC_BLOCK_ROOT_PANIC_MS 120000u
/* S5d″ verified-read report rung. It runs the S5c′ verify path, then reads
 * through both published windows, refuses a write, checks the three
 * native_verified_block_* exports and prints one bounded VREAD line. */
#define GTA4L_EMMC_BLOCK_VREAD_ARG "gta4l-emmc-vread"
#define GTA4L_EMMC_BLOCK_VREAD_OFF 0
#define GTA4L_EMMC_BLOCK_VREAD_ON 1
#define GTA4L_EMMC_BLOCK_VREAD_REFUSED (-1)
#define GTA4L_EMMC_BLOCK_VREAD_CASES 8u
#define GTA4L_EMMC_BLOCK_VREAD_SEQ_BYTES (4u << 20)
#define GTA4L_EMMC_BLOCK_VREAD_LINE_BYTES 512u
#define GTA4L_EMMC_BLOCK_VREAD_REPORT_WORST_BYTES \
	(GTA4L_EMMC_BLOCK_WINDOWS_REPORT_WORST_BYTES + \
	GTA4L_EMMC_BLOCK_VREAD_LINE_BYTES + 1u)
#define GTA4L_EMMC_BLOCK_VREAD_REASON_NONE 0u
#define GTA4L_EMMC_BLOCK_VREAD_REASON_MEDIA 1u
#define GTA4L_EMMC_BLOCK_VREAD_REASON_MEMORY 2u
#define GTA4L_EMMC_BLOCK_VREAD_REASON_READ 3u
#define GTA4L_EMMC_BLOCK_VREAD_REASON_WRITE 4u
#define GTA4L_EMMC_BLOCK_VREAD_REASON_EXPORT 5u
#define GTA4L_EMMC_BLOCK_VREAD_CASE_OS 0u
#define GTA4L_EMMC_BLOCK_VREAD_CASE_SYSTEMOS 1u
#define GTA4L_EMMC_BLOCK_VREAD_CASE_UNALIGNED 2u
#define GTA4L_EMMC_BLOCK_VREAD_CASE_CROSS 3u
#define GTA4L_EMMC_BLOCK_VREAD_CASE_LAST 4u
#define GTA4L_EMMC_BLOCK_VREAD_CASE_SEQ 5u
#define GTA4L_EMMC_BLOCK_VREAD_CASE_WRITE 6u
#define GTA4L_EMMC_BLOCK_VREAD_CASE_EXPORT 7u
#define GTA4L_EMMC_BLOCK_VERIFY_HEADER_BYTES 160u
#define GTA4L_EMMC_BLOCK_VERIFY_SIGNATURE_BYTES 384u
#define GTA4L_EMMC_BLOCK_VERIFY_KEY_BYTES 395u
#define GTA4L_EMMC_BLOCK_VERIFY_BLOCK_BYTES 4096u
/* The verified windows advertise eight 4 KiB segments and read one
 * aligned group per parent request, so a 32 KiB pre-read costs one
 * transport command instead of eight. */
#define GTA4L_EMMC_BLOCK_VERIFY_SEGMENTS 8u
#define GTA4L_EMMC_BLOCK_VERIFY_READ_BYTES \
	(GTA4L_EMMC_BLOCK_VERIFY_SEGMENTS * \
	GTA4L_EMMC_BLOCK_VERIFY_BLOCK_BYTES)
#define GTA4L_EMMC_BLOCK_VERIFY_GENERATION 1u
#ifndef GTA4L_EMMC_BLOCK_VERIFY_OS_BLOCKS
#define GTA4L_EMMC_BLOCK_VERIFY_OS_BLOCKS 1483785u
#endif
#ifndef GTA4L_EMMC_BLOCK_VERIFY_SYSTEMOS_BLOCKS
#define GTA4L_EMMC_BLOCK_VERIFY_SYSTEMOS_BLOCKS 806400u
#endif
#define GTA4L_EMMC_BLOCK_VERIFY_OS_TABLE_BYTES \
	(GTA4L_EMMC_BLOCK_VERIFY_OS_BLOCKS * 32u)
#define GTA4L_EMMC_BLOCK_VERIFY_SYSTEMOS_TABLE_BYTES \
	(GTA4L_EMMC_BLOCK_VERIFY_SYSTEMOS_BLOCKS * 32u)
#define GTA4L_EMMC_BLOCK_VERIFY_REASON_NONE 0u
#define GTA4L_EMMC_BLOCK_VERIFY_REASON_MANIFEST 1u
#define GTA4L_EMMC_BLOCK_VERIFY_REASON_OBJECT 2u
#define GTA4L_EMMC_BLOCK_VERIFY_REASON_READ 3u
#define GTA4L_EMMC_BLOCK_VERIFY_REASON_OPEN 4u
#define GTA4L_EMMC_BLOCK_VERIFY_REASON_BLOCK 5u
#define GTA4L_EMMC_BLOCK_VERIFY_REASON_BUDGET 6u
#define GTA4L_EMMC_BLOCK_VERIFY_REASON_MEMORY 7u
#define GTA4L_EMMC_BLOCK_VERIFY_BUDGET_MS 12000u
#define GTA4L_EMMC_BLOCK_VERIFY_LINE_BYTES 355u

/* The SM-T505N reference placement from board.toml [userdata]: LBA
 * 15,203,328 to 61,071,326, 23,484,415,488 bytes. The driver does not use
 * these for geometry: it finds the live partition by its GPT name, so the
 * same kernel serves SM-T505N, SM-T500 and any later userdata size. The
 * values remain the fixture the host tests and the simulator build their
 * media from. */
#define GTA4L_EMMC_BLOCK_USERDATA_BASE_LBA 15203328u
#define GTA4L_EMMC_BLOCK_USERDATA_BLOCKS 45867999u
#define GTA4L_EMMC_BLOCK_USERDATA_NAME "userdata"
#define GTA4L_EMMC_BLOCK_USERDATA_BASE_BYTES \
	((uint64_t)GTA4L_EMMC_BLOCK_USERDATA_BASE_LBA * \
	GTA4L_EMMC_BLOCK_BYTES)
#define GTA4L_EMMC_BLOCK_USERDATA_SIZE_BYTES \
	((uint64_t)GTA4L_EMMC_BLOCK_USERDATA_BLOCKS * \
	GTA4L_EMMC_BLOCK_BYTES)

/* One-off scratch page for the write qualification: 4 KiB aligned, inside
 * userdata, beyond the padded root image and below the fixed Data store.
 * The scratch run saves this page, writes a pattern, verifies, restores and
 * verifies again; it never enables the persistent Data store. */
#define GTA4L_EMMC_SCRATCH_LBA 0x03000000u

struct gta4l_emmc_block_window {
	char name[GTA4L_EMMC_BLOCK_WINDOWS_NAME_BYTES];
	uint64_t offset;
	uint64_t size;
	uint32_t block_size;
	uint32_t flags;
	uint8_t sha256[GTA4L_EMMC_BLOCK_WINDOWS_SHA256_BYTES];
};

struct gta4l_emmc_block_manifest {
	uint32_t valid;
	uint32_t reason;
	uint32_t version;
	uint32_t count;
	uint32_t object_count;
	uint64_t image_bytes;
	uint8_t header_sha256[GTA4L_EMMC_BLOCK_WINDOWS_SHA256_BYTES];
	uint8_t manifest_sha256[GTA4L_EMMC_BLOCK_WINDOWS_SHA256_BYTES];
	struct gta4l_emmc_block_window
	    window[GTA4L_EMMC_BLOCK_WINDOWS_MAX];
	struct gta4l_emmc_block_window
	    object[GTA4L_EMMC_BLOCK_WINDOWS_OBJECT_MAX];
};

struct gta4l_emmc_block_report {
	uint32_t rc;
	uint32_t stop;
	uint32_t mode;
	uint32_t capacity_blocks;
	uint32_t block_size;
	uint64_t bytes;
	uint32_t bus_width;
	uint32_t timing;
	uint32_t clock_hz;
	uint32_t online;
	uint32_t write_protected;
	uint64_t requests;
	uint64_t blocks;
	uint64_t failures;
	uint32_t max_request_blocks;
	uint32_t first_fail_valid;
	uint64_t first_fail_block;
	int32_t first_fail_error;
	uint64_t requested_blocks;
	uint64_t cmd17_reads;
	uint64_t cmd18_chunks;
	uint64_t cmd18_blocks;
	uint64_t chunk_failures;
	uint64_t stop_attempts;
	uint64_t stop_failures;
	int32_t last_stop_result;
	uint32_t media_valid;
	uint32_t whole;
	uint64_t base;
	uint64_t size;
	uint32_t writable;
	const char *content;
	uint32_t part_count;
	uint32_t part_expected;
	uint32_t part_wait_ms;
	uint32_t part_error;
	uint32_t part_reported;
	struct gta4l_emmc_block_part part[GTA4L_EMMC_BLOCK_PART_REPORT];
	/* Opt-in bounded partition-publication observation. part_obs is the
	 * enable flag; the observation is a count-only instrument and
	 * part_obs_complete is always an explicit non-claim (0). */
	uint32_t part_obs;
	uint32_t part_obs_samples;
	uint32_t part_obs_first;
	uint32_t part_obs_first_ms;
	uint32_t part_obs_first_nz;
	uint32_t part_obs_first_nz_ms;
	uint32_t part_obs_final;
	uint32_t part_obs_final_ms;
	uint32_t part_obs_changes;
	uint32_t part_obs_stable;
	uint32_t part_obs_stable_ms;
	uint32_t part_obs_deadline_ms;
	uint32_t part_obs_timed_out;
	uint32_t part_obs_none;
	uint32_t part_obs_error;
	uint32_t part_obs_slots;
	uint32_t part_obs_reported;
	uint32_t part_obs_complete;
	/* Opt-in exact GPT-to-IOMedia comparator. partmap selects the PARTMAP
	 * report form; every field is a bounded count or a boolean. */
	uint32_t partmap;
	uint32_t partmap_gpt;
	uint32_t partmap_reason;
	uint32_t partmap_slots;
	uint32_t partmap_used;
	uint32_t partmap_pmbr;
	uint32_t partmap_hdr;
	uint32_t partmap_arr;
	uint32_t partmap_bak;
	uint32_t partmap_xcheck;
	uint32_t partmap_media;
	uint32_t partmap_match;
	uint32_t partmap_missing;
	uint32_t partmap_extra;
	uint32_t partmap_dup;
	uint32_t partmap_nested;
	uint32_t partmap_prop;
	uint32_t partmap_samples;
	uint32_t partmap_changes;
	uint32_t partmap_stable;
	uint32_t partmap_stable_ms;
	uint32_t partmap_deadline_ms;
	uint32_t partmap_timed_out;
	uint32_t partmap_budget;
	uint32_t partmap_reads;
	uint32_t partmap_blocks;
	uint32_t partmap_fails;
	uint32_t partmap_cancel;
	uint32_t partmap_complete;
	/* Bounded comparator read detail. state is one of the
	 * GTA4L_EMMC_BLOCK_PARTMAP_READ_* values; status is the raw 32-bit
	 * IOReturn and actual is the returned UInt64 byte count. */
	uint32_t partmap_read_state;
	uint32_t partmap_read_blocks;
	uint32_t partmap_read_bytes;
	uint32_t partmap_read_desc_len;
	uint32_t partmap_read_desc_dir;
	int32_t partmap_read_status;
	uint64_t partmap_read_lba;
	uint64_t partmap_read_actual;
	/* Opt-in bounded read-only IOMedia content qualification. Each case is
	 * a fixed range whose SHA-256 is pinned from retained evidence. */
	uint32_t partread;
	uint32_t partread_cases;
	uint32_t partread_passed;
	uint32_t partread_failed;
	uint32_t partread_reason;
	uint32_t partread_complete;
	uint32_t partread_reads;
	uint32_t partread_blocks;
	uint32_t partread_bytes;
	uint32_t partread_fails;
	uint32_t partread_cancel;
	uint32_t partread_budget;
	uint32_t partread_media;
	uint32_t partread_part;
	uint32_t partread_capacity;
	uint32_t partread_last_index;
	uint32_t partread_last_target;
	uint32_t partread_last_blocks;
	uint64_t partread_last_offset;
	uint32_t partread_last_ok;
	int32_t partread_last_status;
	uint64_t partread_last_actual;
	uint8_t partread_last_digest[16];
	uint32_t partread_fail_index;
	uint32_t partread_fail_reason;
	int32_t partread_fail_status;
	uint64_t partread_fail_actual;
	uint8_t partread_fail_digest[16];
	/* Opt-in bounded read-only unaligned IOMedia qualification. Each case
	 * is a fixed byte range whose SHA-256 is pinned from retained
	 * evidence; span is the deblocker's aligned byte count. */
	uint32_t deblock;
	uint32_t deblock_cases;
	uint32_t deblock_passed;
	uint32_t deblock_failed;
	uint32_t deblock_reason;
	uint32_t deblock_complete;
	uint32_t deblock_reads;
	uint32_t deblock_bytes;
	uint32_t deblock_span;
	uint32_t deblock_blocks;
	uint32_t deblock_fails;
	uint32_t deblock_cancel;
	uint32_t deblock_budget;
	uint32_t deblock_media;
	uint32_t deblock_part;
	uint32_t deblock_segments;
	uint32_t deblock_capacity;
	uint32_t deblock_last_index;
	uint32_t deblock_last_target;
	uint64_t deblock_last_start;
	uint32_t deblock_last_length;
	uint32_t deblock_last_span;
	int32_t deblock_last_status;
	uint64_t deblock_last_actual;
	uint8_t deblock_last_digest[16];
	uint32_t deblock_fail_index;
	uint32_t deblock_fail_reason;
	int32_t deblock_fail_status;
	uint64_t deblock_fail_actual;
	uint8_t deblock_fail_digest[16];
	/* Opt-in deterministic IOBreaker breakup qualification. The mode
	 * advertises eight read blocks and three segments; each case records
	 * the observed driver-level decomposition and the digest prefix. */
	uint32_t breakup;
	uint32_t breakup_cases;
	uint32_t breakup_passed;
	uint32_t breakup_failed;
	uint32_t breakup_reason;
	uint32_t breakup_complete;
	uint32_t breakup_reads;
	uint32_t breakup_bytes;
	uint32_t breakup_span;
	uint32_t breakup_blocks;
	uint32_t breakup_subrequests;
	uint32_t breakup_max;
	uint32_t breakup_foreign;
	uint32_t breakup_fails;
	uint32_t breakup_cancel;
	uint32_t breakup_budget;
	uint32_t breakup_media;
	uint32_t breakup_part;
	uint32_t breakup_limit;
	uint32_t breakup_segments;
	uint32_t breakup_capacity;
	uint32_t breakup_last_index;
	uint32_t breakup_last_target;
	uint64_t breakup_last_start;
	uint32_t breakup_last_length;
	uint32_t breakup_last_span;
	int32_t breakup_last_status;
	uint64_t breakup_last_actual;
	uint32_t breakup_last_subrequests;
	uint32_t breakup_last_blocks;
	uint32_t breakup_last_max;
	uint8_t breakup_last_digest[16];
	uint32_t breakup_fail_index;
	uint32_t breakup_fail_reason;
	int32_t breakup_fail_status;
	uint64_t breakup_fail_actual;
	uint32_t breakup_fail_target;
	uint64_t breakup_fail_start;
	uint32_t breakup_fail_length;
	uint32_t breakup_fail_span;
	uint32_t breakup_fail_subrequests;
	uint32_t breakup_fail_blocks;
	uint32_t breakup_fail_max;
	uint8_t breakup_fail_digest[16];
	/* Opt-in bounded aligned read sweep. Each boot-partition case is read
	 * by the direct CMD17 reference path and by the real media path; the
	 * two buffers are compared byte-for-byte. The two digests are
	 * 16-byte prefixes of the media and reference SHA-256. */
	uint32_t sweep;
	uint32_t sweep_cases;
	uint32_t sweep_passed;
	uint32_t sweep_failed;
	uint32_t sweep_reason;
	uint32_t sweep_complete;
	uint32_t sweep_reads;
	uint32_t sweep_bytes;
	uint32_t sweep_span;
	uint32_t sweep_blocks;
	uint32_t sweep_subrequests;
	uint32_t sweep_max;
	uint32_t sweep_foreign;
	uint32_t sweep_fails;
	uint32_t sweep_cancel;
	uint32_t sweep_budget;
	uint32_t sweep_media;
	uint32_t sweep_part;
	uint32_t sweep_refs;
	uint32_t sweep_refbytes;
	uint32_t sweep_anchor;
	uint32_t sweep_mismatches;
	uint32_t sweep_limit;
	uint32_t sweep_segments;
	uint32_t sweep_capacity;
	uint32_t sweep_last_index;
	uint32_t sweep_last_target;
	uint64_t sweep_last_start;
	uint32_t sweep_last_length;
	uint32_t sweep_last_span;
	int32_t sweep_last_status;
	uint64_t sweep_last_actual;
	uint32_t sweep_last_subrequests;
	uint32_t sweep_last_blocks;
	uint32_t sweep_last_max;
	uint32_t sweep_last_ref;
	uint32_t sweep_last_refbytes;
	int32_t sweep_last_refstatus;
	uint32_t sweep_last_mvalid;
	uint32_t sweep_last_mismatch;
	uint8_t sweep_last_digest[16];
	uint8_t sweep_last_refdigest[16];
	uint32_t sweep_fail_index;
	uint32_t sweep_fail_reason;
	int32_t sweep_fail_status;
	uint64_t sweep_fail_actual;
	uint32_t sweep_fail_target;
	uint64_t sweep_fail_start;
	uint32_t sweep_fail_length;
	uint32_t sweep_fail_span;
	uint32_t sweep_fail_subrequests;
	uint32_t sweep_fail_blocks;
	uint32_t sweep_fail_max;
	uint32_t sweep_fail_ref;
	uint32_t sweep_fail_refbytes;
	int32_t sweep_fail_refstatus;
	uint32_t sweep_fail_mvalid;
	uint32_t sweep_fail_mismatch;
	uint8_t sweep_fail_digest[16];
	uint8_t sweep_fail_refdigest[16];
	/* Opt-in single-window read-only consumer. A distinct IOService client
	 * opens the BOOT partition, reads 1,024 bytes through the production
	 * advertisement and records the observed SHA-256 prefix. Option A
	 * compares that prefix on the host, so complete=1 covers transport,
	 * attribution, open/close and allocation only. */
	uint32_t consume;
	uint32_t consume_cases;
	uint32_t consume_passed;
	uint32_t consume_failed;
	uint32_t consume_reason;
	uint32_t consume_complete;
	uint32_t consume_reads;
	uint32_t consume_bytes;
	uint32_t consume_span;
	uint32_t consume_blocks;
	uint32_t consume_subrequests;
	uint32_t consume_max;
	uint32_t consume_foreign;
	uint32_t consume_fails;
	uint32_t consume_cancel;
	uint32_t consume_budget;
	uint32_t consume_media;
	uint32_t consume_part;
	uint32_t consume_limit;
	uint32_t consume_segments;
	uint32_t consume_capacity;
	uint32_t consume_open;
	uint32_t consume_close;
	uint32_t consume_alloc;
	uint32_t consume_client;
	uint32_t consume_mismatch;
	uint32_t consume_last_index;
	uint32_t consume_last_target;
	uint64_t consume_last_start;
	uint32_t consume_last_length;
	uint32_t consume_last_span;
	int32_t consume_last_status;
	uint64_t consume_last_actual;
	uint32_t consume_last_subrequests;
	uint32_t consume_last_blocks;
	uint32_t consume_last_max;
	uint8_t consume_last_digest[16];
	uint32_t consume_fail_index;
	uint32_t consume_fail_reason;
	int32_t consume_fail_status;
	uint64_t consume_fail_actual;
	uint32_t consume_fail_target;
	uint64_t consume_fail_start;
	uint32_t consume_fail_length;
	uint32_t consume_fail_span;
	uint32_t consume_fail_requested;
	uint32_t consume_fail_completed;
	uint8_t consume_fail_digest[16];
	/* Opt-in N10.16 staged 4-bit SDR width publication at the existing
	 * 400 kHz. The mode reads one pinned two-block BOOT window at 1-bit,
	 * switches the card and host to 4-bit with the verified helper,
	 * re-reads the same window and compares it byte-for-byte, then
	 * reverts to 1-bit with the captured baseline. No expected digest is
	 * compiled in; the host compares both printed prefixes with the
	 * packaged image after the run. */
	uint32_t width;
	uint32_t width_cases;
	uint32_t width_passed;
	uint32_t width_failed;
	uint32_t width_reason;
	uint32_t width_complete;
	uint32_t width_switch;
	uint32_t width_verified;
	uint32_t width_hb;
	uint32_t width_ha;
	uint32_t width_rb;
	uint32_t width_cmd6;
	uint32_t width_revert;
	uint32_t width_rverified;
	uint32_t width_rhb;
	uint32_t width_rha;
	uint32_t width_rcmd6;
	uint32_t width_reads;
	uint32_t width_bytes;
	uint32_t width_blocks;
	uint32_t width_subrequests;
	uint32_t width_max;
	uint32_t width_match;
	uint32_t width_mismatch;
	uint32_t width_fails;
	uint32_t width_cancel;
	uint32_t width_budget;
	uint32_t width_limit;
	uint32_t width_segments;
	uint32_t width_capacity;
	uint32_t width_last_index;
	uint64_t width_last_lba;
	uint64_t width_last_start;
	uint32_t width_last_length;
	uint32_t width_last_span;
	int32_t width_last_status;
	uint64_t width_last_actual;
	uint32_t width_last_subrequests;
	uint32_t width_last_blocks;
	uint32_t width_last_max;
	uint8_t width_last_digest[16];
	uint8_t width_last_predigest[16];
	uint32_t width_last_match;
	uint32_t width_fail_stage;
	int32_t width_fail_status;
	uint64_t width_fail_actual;
	uint8_t width_fail_digest[16];
	/* Opt-in N10.17 sustained 4-bit published-media read qualification.
	 * Four fixed two-block BOOT reads at 4-bit, each compared to the
	 * same-boot 1-bit reference slice, then a verified 1-bit revert. New
	 * numeric fields are capped at u32 so the bounded report fits. */
	uint32_t widthhold;
	uint32_t widthhold_cases;
	uint32_t widthhold_passed;
	uint32_t widthhold_failed;
	uint32_t widthhold_reason;
	uint32_t widthhold_complete;
	uint32_t widthhold_switch;
	uint32_t widthhold_verified;
	uint32_t widthhold_hb;
	uint32_t widthhold_ha;
	uint32_t widthhold_rb;
	uint32_t widthhold_cmd6;
	uint32_t widthhold_refs;
	uint32_t widthhold_refbytes;
	uint32_t widthhold_refblocks;
	int32_t widthhold_refstatus;
	uint32_t widthhold_refchunks;
	uint32_t widthhold_refstops;
	uint32_t widthhold_refstopfail;
	uint8_t widthhold_refdigest[16];
	uint32_t widthhold_reads;
	uint32_t widthhold_bytes;
	uint32_t widthhold_blocks;
	uint32_t widthhold_subrequests;
	uint32_t widthhold_max;
	uint32_t widthhold_c18;
	uint32_t widthhold_stops;
	uint32_t widthhold_stopfail;
	uint32_t widthhold_match;
	uint32_t widthhold_mismatch;
	uint32_t widthhold_fails;
	uint32_t widthhold_foreign;
	uint32_t widthhold_cancel;
	uint32_t widthhold_budget;
	uint8_t widthhold_obsdigest[16];
	uint32_t widthhold_partbase;
	uint32_t widthhold_partsize;
	uint32_t widthhold_partro;
	uint32_t widthhold_partdiag;
	uint32_t widthhold_revert;
	uint32_t widthhold_rverified;
	uint32_t widthhold_rhb;
	uint32_t widthhold_rha;
	uint32_t widthhold_rcmd6;
	int32_t widthhold_rstatus;
	uint32_t widthhold_limit;
	uint32_t widthhold_segments;
	uint32_t widthhold_capacity;
	uint32_t widthhold_last_index;
	uint32_t widthhold_last_lba;
	uint32_t widthhold_last_start;
	uint32_t widthhold_last_length;
	uint32_t widthhold_last_span;
	uint32_t widthhold_last_actual;
	int32_t widthhold_last_status;
	uint32_t widthhold_last_subrequests;
	uint32_t widthhold_last_blocks;
	uint32_t widthhold_last_max;
	uint8_t widthhold_last_digest[16];
	uint8_t widthhold_last_predigest[16];
	uint32_t widthhold_last_match;
	uint32_t widthhold_fail_index;
	int32_t widthhold_fail_status;
	uint32_t widthhold_fail_actual;
	uint32_t widthhold_fail_start;
	uint32_t widthhold_fail_length;
	uint32_t widthhold_fail_span;
	uint32_t widthhold_fail_blocks;
	uint32_t widthhold_fail_max;
	uint8_t widthhold_fail_digest[16];
	/* N10.24 bounded published-media marker and mode. The widthpub report
	 * reuses the widthhold field block; widthpub != 0 selects the
	 * WIDTHPUB formatter prefix and widthpub_pub is the `pub` marker. */
	uint32_t widthpub;
	uint32_t widthpub_pub;
	/* S1 staged HS timing with the widest verified bus (B2 start path).
	 * The marker is set before the first start-path operation. wtry is
	 * always 8; wfall records that the 8-bit attempt failed and 4-bit
	 * won; wroll is set only after that failure reported a verified
	 * rollback. The read fields are added by the B3 report thread. */
	uint32_t speed;
	uint32_t speed_hs;
	uint32_t speed_hsrb;
	uint32_t speed_hsa;
	uint32_t speed_rcg;
	uint32_t speed_hispd;
	uint32_t speed_wtry;
	uint32_t speed_wfall;
	uint32_t speed_wroll;
	uint32_t speed_wid;
	uint32_t speed_verified;
	uint32_t speed_hb;
	uint32_t speed_ha;
	uint32_t speed_cmd6;
	uint32_t speed_base;
	uint32_t speed_revert;
	uint32_t speed_rverified;
	uint32_t speed_rhb;
	uint32_t speed_rha;
	uint32_t speed_rcmd6;
	int32_t speed_rstatus;
	uint32_t speed_hsrevert;
	uint32_t speed_hsverified;
	uint32_t speed_rhsb;
	uint32_t speed_rhs;
	uint32_t speed_rclk;
	uint32_t speed_fail_stage;
	int32_t speed_fail_status;
	/* B3 report-thread fields. Each pass hashes the whole 4 KiB window;
	 * ticks are platform-counter deltas and hz is the same counter's
	 * frequency. req counts the eight two-block requests; partial marks
	 * a short transfer, budget the shared loop expiry, pub the media and
	 * BOOT publication, and partdiag the discovery diagnostic. */
	uint32_t speed_bytes1;
	uint64_t speed_ticks1;
	uint32_t speed_hz;
	uint8_t speed_dig1[16];
	uint32_t speed_bytes2;
	uint64_t speed_ticks2;
	uint8_t speed_dig2[16];
	uint32_t speed_req;
	uint32_t speed_fails;
	uint32_t speed_cancel;
	uint32_t speed_budget;
	uint32_t speed_partial;
	uint32_t speed_pub;
	uint32_t speed_partdiag;
	uint32_t speed_limit;
	uint32_t speed_segments;
	uint32_t speed_capacity;
	/* B8 per-request phase accounting for the same S1 window. Ticks are
	 * platform-counter deltas at speed_hz. `req`/`blk` match the eight
	 * two-block requests; `io` is the client call, `bus` the adapter's
	 * block read, and `core` the CMD18 helper; `inh`/`cmd`/`dat`/`stop`
	 * are the core phases. `win` is ticks1 + ticks2. */
	uint32_t speedio_req;
	uint32_t speedio_blk;
	uint64_t speedio_inh;
	uint64_t speedio_cmd;
	uint64_t speedio_dat;
	uint64_t speedio_stop;
	uint64_t speedio_core;
	uint64_t speedio_bus;
	uint64_t speedio_io;
	uint64_t speedio_win;
	/* S2 sustained bulk read. bulk != 0 selects the BULK/BULKFAIL lines.
	 * region/chunks/bytes describe the stream (bytes is the verified
	 * prefix, chunks the completed 64-block requests), ticks the stream
	 * wall time at hz, digest the SHA-256 prefix of exactly those bytes.
	 * windows is the fixed 80-window set; wpass the matching count and
	 * wfail/woffset the first failing window (1-based) and its block
	 * offset. seed lets the host recompute the offsets. */
	uint32_t bulk;
	uint32_t bulk_region;
	uint32_t bulk_chunks;
	uint32_t bulk_bytes;
	uint32_t bulk_windows;
	uint32_t bulk_wpass;
	uint32_t bulk_wfail;
	uint32_t bulk_woffset;
	uint32_t bulk_seed;
	uint32_t bulk_fail_stage;
	int32_t bulk_fail_status;
	uint32_t bulk_cancel;
	uint32_t bulk_budget;
	uint64_t bulk_ticks;
	uint64_t bulk_hz;
	uint8_t bulk_digest[16];
	/* S2.1 bulk data-phase split and one-shot register snapshot. All
	 * values are u32 so the BULKIO bound is at most ten decimal digits
	 * per counter or eight hex digits per register. brr/drain/polls/
	 * delays are the CMD18 loop accounting; sha is the incremental
	 * SHA-256 update time; the register fields are raw reads taken in
	 * HS/8-bit immediately before the stream. caps0/caps1 are SDHCI
	 * 0x40/0x44, dll is 0x200/0x208, vendor is 0x20C/0x250, and rcg is
	 * GCC SDCC1 APPS CFG/M/N/D. */
	uint32_t bulkio_brr;
	uint32_t bulkio_drain;
	uint32_t bulkio_cal;
	uint32_t bulkio_polls;
	uint32_t bulkio_delays;
	uint32_t bulkio_sha;
	/* Bulk digest provider: 0 = portable core transform, 1 = libkern
	 * SHA-256 (corecrypto). The choice is latched in the bulk context so
	 * init/update/final cannot disagree. */
	uint32_t bulkio_sha_provider;
	uint32_t bulkio_host_control;
	uint32_t bulkio_clock_control;
	uint32_t bulkio_present;
	uint32_t bulkio_caps0;
	uint32_t bulkio_caps1;
	uint32_t bulkio_dll_config;
	uint32_t bulkio_dll_status;
	uint32_t bulkio_vendor_spec;
	uint32_t bulkio_vendor_spec3;
	uint32_t bulkio_rcg_cfg;
	uint32_t bulkio_rcg_m;
	uint32_t bulkio_rcg_n;
	uint32_t bulkio_rcg_d;
	/* B10.2 read-only SMMU gate. smmu selects the line; stage is the
	 * pre/read/done marker, scr0/id0 the global registers, nsmrg the
	 * ID0 stream count, index/smr the matching entry (index is
	 * 0xffffffff when none matched), s2cr its value, cb the S2CR
	 * context bank and decision the bypass/fault/translate/map-fail
	 * verdict. */
	uint32_t smmu;
	uint32_t smmu_stage;
	uint32_t smmu_scr0;
	uint32_t smmu_id0;
	uint32_t smmu_nsmrg;
	uint32_t smmu_index;
	uint32_t smmu_smr;
	uint32_t smmu_s2cr;
	uint32_t smmu_cb;
	uint32_t smmu_decision;
	/* B10.7 read-only context-bank census. cb_line selects the SMMUCB
	 * line; id1/gfsr and valid/matches/share summarize the global scan;
	 * cbar/sctlr/tcr/ttbr0/fsr are the matched bank; last_* is the
	 * highest context bank; pfsr/pgfsr are the post-DMA re-read. */
	uint32_t smmu_cb_line;
	uint32_t smmu_id1;
	uint32_t smmu_id2;
	uint32_t smmu_gfsr;
	uint32_t smmu_gfsynr0;
	uint32_t smmu_valid;
	uint32_t smmu_matches;
	uint32_t smmu_share;
	uint32_t smmu_cbar;
	uint32_t smmu_sctlr;
	uint32_t smmu_tcr;
	uint64_t smmu_ttbr0;
	uint32_t smmu_fsr;
	uint32_t smmu_last_index;
	uint32_t smmu_last_sctlr;
	uint32_t smmu_last_cbar;
	uint32_t smmu_pfsr;
	uint32_t smmu_pgfsr;
	/* B10.3 ADMA2 sub-mode. `dma` selects the DMA line; mode is 1 for
	 * 32-bit ADMA2, smmu mirrors the gate decision, cmp_pass/total the
	 * fixed comparison window, canary/poison its integrity checks, and
	 * the stream fields mirror BULK. req/blk count the DMA transfers that
	 * went through the block-stack read path (stream plus windows) so a
	 * diagnostic bypass cannot satisfy the same workload. ast/aaddr/desc
	 * identify the first ADMA fault, stage the first failure and budget
	 * the stream exit. */
	uint32_t dma;
	uint32_t dma_mode;
	uint32_t dma_smmu;
	uint32_t dma_cmp_pass;
	uint32_t dma_cmp_total;
	uint32_t dma_canary;
	uint32_t dma_poison;
	uint32_t dma_chunks;
	uint32_t dma_bytes;
	uint32_t dma_requests;
	uint32_t dma_blocks;
	uint64_t dma_ticks;
	uint64_t dma_dat;
	uint32_t dma_fails;
	uint32_t dma_stage;
	uint32_t dma_ast;
	uint32_t dma_aaddr;
	uint32_t dma_desc;
	uint32_t dma_budget;
	uint32_t dma_skip;
	/* B10.12 failure-only capture. `diag` gates the DMADIAG line; `cache`
	 * is bit 0 table store, bit 1 buffer store and bit 2 buffer flush.
	 * tp/bp are the table/buffer physicals, ent/db the built entry and
	 * descriptor-byte counts, err/nrm/ps the SDHCI error/normal/present
	 * values, hc1/hc2/sa0 the command-time Host Control and ADMA address
	 * readbacks, and d0-d3 the first 32 bytes of the CPU-side table. */
	uint32_t dma_diag;
	uint32_t dma_cache;
	uint32_t dma_tp;
	uint32_t dma_bp;
	uint32_t dma_ent;
	uint32_t dma_db;
	uint32_t dma_err;
	uint32_t dma_nrm;
	uint32_t dma_ps;
	uint32_t dma_hc1;
	uint32_t dma_hc2;
	uint32_t dma_sa0;
	uint64_t dma_d0;
	uint64_t dma_d1;
	uint64_t dma_d2;
	uint64_t dma_d3;
	uint32_t read_attempted;
	uint32_t read_ok;
	uint64_t read_bytes;
	uint32_t read_sum;
	uint32_t baseline_sum;
	uint32_t same;
	/* Mode-3 controlled qualification. Reason codes: 0 qualified,
	 * 1 reference unavailable, 2 request status/length failure,
	 * 3 exact-byte mismatch, 4 unexpected command/stop shape,
	 * 5 ambiguous capture. The reference is a same-boot direct
	 * CMD17 read of the primary GPT array; the controlled requests
	 * are explicit IOMedia reads through the real adapter path. */
	uint32_t qual_ref_valid;
	uint64_t qual_ref_lba;
	uint32_t qual_ref_blocks;
	uint32_t qual_two_attempted;
	uint32_t qual_two_ok;
	uint32_t qual_two_reason;
	uint32_t qual_two_bytes;
	uint32_t qual_two_mismatch_valid;
	uint32_t qual_two_mismatch_offset;
	uint32_t qual_two_matches;
	uint32_t qual_two_cmd18;
	uint32_t qual_two_cmd17;
	uint32_t qual_two_stops;
	uint32_t qual_two_stop_failures;
	uint32_t qual_three_attempted;
	uint32_t qual_three_ok;
	uint32_t qual_three_reason;
	uint32_t qual_three_bytes;
	uint32_t qual_three_mismatch_valid;
	uint32_t qual_three_mismatch_offset;
	uint32_t qual_three_matches;
	uint32_t qual_three_cmd18;
	uint32_t qual_three_cmd17;
	uint32_t qual_three_stops;
	uint32_t qual_three_stop_failures;
	uint32_t snapshot_locked;
	uint32_t fail_valid;
	uint32_t fail_stage;
	int32_t fail_code;
	/* S3 live held-terminal rung. `live` selects the LIVE/LIVEFAIL lines
	 * and `live_mode` is 0 held (S3a) or 1 force-slow. `live_held` is 1
	 * only when the bus was left at HS/8-bit with no revert, in which
	 * case `live_revert`/`live_rverified`/`live_rclk` stay zero.
	 * `live_bytes`/`live_digest` cover the verified stream prefix and
	 * `live_idle_ms`/`live_reread`/`live_reread_digest` the 5,000 ms
	 * hold and the deterministic 2-block re-read. `live_errors`,
	 * `live_recoveries` and `live_notified` are the S3b lifetime
	 * counters and stay zero in S3a; `live_budget` is the re-read
	 * budget exit. */
	uint32_t live;
	uint32_t live_mode;
	uint32_t live_held;
	uint32_t live_degraded;
	uint32_t live_online;
	uint32_t live_errors;
	uint32_t live_recoveries;
	uint32_t live_notified;
	uint64_t live_bytes;
	uint8_t live_digest[16];
	uint32_t live_idle_ms;
	uint32_t live_reread;
	uint8_t live_reread_digest[16];
	uint32_t live_revert;
	uint32_t live_rverified;
	uint32_t live_rclk;
	uint32_t live_budget;
	uint32_t live_fail_stage;
	int32_t live_fail_status;
	uint32_t live_fail_window;
	uint32_t live_fail_offset;
	/* S4 windows rung. `windows` selects the WINDOWS line and the compact
	 * SPEED form. `windows_valid` is the manifest parser result and
	 * `windows_reason` its first failure. `windows_count`,
	 * `windows_image_bytes` and the entries mirror the SHNGROOT header;
	 * `windows_manifest_digest` is the whole 4096-byte header SHA-256 and
	 * `windows_header_digest[w][0/1]` the first/last 1 MiB of each window.
	 * `windows_apfs` marks a matched Apple_APFS GPT entry in the OS window;
	 * the container UUID comes from that entry's NXSB. `windows_volume_uuid`
	 * is the OS volume and `windows_system_volume_uuid` the SystemOS volume,
	 * both discovered from the canonical IOMedia `UUID` match. */
	uint32_t windows;
	uint32_t windows_valid;
	uint32_t windows_reason;
	uint32_t windows_count;
	uint64_t windows_image_bytes;
	/* Last userdata partition match count and the discovery wait that
	 * produced it. Both are reported on success and on failure, so a
	 * reason=15 carries whether the partition was absent (pmc=0) or
	 * duplicated (pmc>1) and how long the rung waited (pwait). */
	uint32_t windows_match_count;
	uint32_t windows_partition_wait_ms;
	/* Window-phase read elapsed time and 32 KiB chunk count. On a
	 * reason=18 they show how far the hashing got before the budget. */
	uint32_t windows_read_ms;
	uint32_t windows_read_chunks;
	/* 1 when the verify rung's table load ran through the qualified
	 * ADMA2 path. The WINDOWS line carries it so a PIO fallback is
	 * visible without a separate DMA line. */
	uint32_t windows_dma;
	uint8_t windows_manifest_digest[GTA4L_EMMC_BLOCK_WINDOWS_SHA256_BYTES];
	struct gta4l_emmc_block_window
	    windows_entry[GTA4L_EMMC_BLOCK_WINDOWS_MAX];
	uint8_t windows_header_digest[GTA4L_EMMC_BLOCK_WINDOWS_MAX][2]
	    [GTA4L_EMMC_BLOCK_WINDOWS_SHA256_BYTES];
	uint32_t windows_apfs;
	uint8_t windows_container_uuid[GTA4L_EMMC_BLOCK_WINDOWS_UUID_BYTES];
	uint8_t windows_volume_uuid[GTA4L_EMMC_BLOCK_WINDOWS_UUID_BYTES];
	uint8_t windows_system_volume_uuid[GTA4L_EMMC_BLOCK_WINDOWS_UUID_BYTES];
	uint32_t windows_phase;
	uint32_t windows_published;
	uint32_t windows_publish_error;
	/* S5c verify rung. `verify` selects the VERIFY line; `verify_valid`
	 * is the policy/edge verdict (1 both policies opened and every sampled
	 * block verified). `verify_os`/`verify_systemos` report each policy
	 * open, `verify_blocks` the verified 4096-byte block count,
	 * `verify_ms` the elapsed time, `verify_fail_block` the first failing
	 * block index and the two digest prefixes the enrolled envelope
	 * SHA-384 prefixes. */
	uint32_t verify;
	uint32_t verify_valid;
	uint32_t verify_reason;
	uint32_t verify_os;
	uint32_t verify_systemos;
	uint32_t verify_blocks;
	uint32_t verify_ms;
	/* Per-phase milliseconds: table read/copy, envelope hashing,
	 * vr_open, and the sampled edge verification. They separate a
	 * transport stall from a crypto or policy stall. */
	uint32_t verify_load_ms;
	uint32_t verify_hash_ms;
	uint32_t verify_open_ms;
	uint32_t verify_edge_ms;
	uint32_t verify_fail_block;
	/* First failing read inside the table load: object index, byte
	 * offset, requested length, IOReturn and actual byte count. A
	 * verify_ms/reason pair alone could not separate an unaligned
	 * request from a transport error. */
	uint32_t verify_fail_object;
	uint64_t verify_fail_offset;
	uint32_t verify_fail_length;
	int32_t verify_fail_status;
	uint64_t verify_fail_actual;
	uint8_t verify_os_sha384[16];
	uint8_t verify_systemos_sha384[16];
	/* S5d″ VREAD rung. `vread` selects the line; `vread_mask` is the
	 * per-case pass bitmask (OS block0, SystemOS block0, unaligned,
	 * cross-span, final partial, sequential, write refused, exports).
	 * `vread_spans` counts every verified 4096-byte span and
	 * `vread_mismatches` is the required zero. `vread_seq_ms` is the
	 * measured 4 MiB sequential time; the two digest prefixes cover the
	 * concatenated fixed cases and the sequential read. */
	uint32_t vread;
	uint32_t vread_cases;
	/* S5d‴ target fields. `vread_msize` is the OS whole-media size the
	 * reads used (the volume media above it refuses a linear read);
	 * `vread_mwhole` is 1 only when both windows resolved to exactly one
	 * whole media of the window size; `vread_case_status` packs one hex
	 * nibble per case (0 ok, 1 BadArgument, 2 NotOpen, 3 IOError,
	 * 4 short, 5 NotPermitted, 6 NoMedia, 0xf other). */
	uint64_t vread_msize;
	uint32_t vread_mwhole;
	uint32_t vread_case_status;
	/* Per-window target diagnostics (OS, SystemOS). Packed:
	 * depth[7:0], whole-node count[15:8], code[23:16]
	 * (0 ok, 1 no volume, 2 depth, 3 no media under the window,
	 * 4 size mismatch, 5 open failed), then flags bit24 writable,
	 * bit25 opened, bit26 volume found. */
	uint32_t vread_mdiag[2];
	uint32_t vread_passed;
	uint32_t vread_failed;
	uint32_t vread_reason;
	uint32_t vread_mask;
	uint32_t vread_windows;
	uint32_t vread_spans;
	uint32_t vread_mismatches;
	uint32_t vread_write;
	uint32_t vread_exports;
	uint32_t vread_seq_ms;
	uint64_t vread_seq_bytes;
	uint32_t vread_fail_case;
	int32_t vread_fail_status;
	uint64_t vread_fail_block;
	uint64_t vread_fail_actual;
	uint8_t vread_digest[16];
	uint8_t vread_seq_digest[16];
	/* First failing window (manifest slot; 0xffffffff on success), the
	 * OR of its media-stage bits, and the failing wait's poll count and
	 * elapsed milliseconds. */
	uint32_t windows_fail_slot;
	uint32_t windows_fail_diag;
	uint32_t windows_media_polls;
	uint32_t windows_media_wait_ms;
	uint32_t windows_media[GTA4L_EMMC_BLOCK_WINDOWS_MAX];
};

/* Count whole boot-argument tokens with this exact name (name=value). A
 * prefix or suffix does not match. */
uint32_t gta4l_emmc_block_token_count(const char *arguments,
    const char *name);

/* Select the diagnostic mode from the boot-argument facts. A probe-family
 * argument, another SDHCI diagnostic or a duplicate block token makes a
 * block request a refusal, not a silent second user of the controller.
 * Publish-only mode 2 is deferred and is also a refusal in this batch.
 * Mode 1 keeps the CMD17 backend; mode 3 selects the same report mode with
 * two-sector CMD18 chunks. */
int gta4l_emmc_block_mode_select(int arg_present, int arg_value,
    int probe_present, int other_conflict, int duplicate_tokens);

/* Select the orthogonal partition-publication observation. The token is
 * accepted only when exactly one block mode 1/3 token is selected, the token
 * value is exactly 1 and the token is not duplicated. A token without a block
 * selection is refused, not inert, so a mistyped diagnostic cannot silently
 * fall back to the legacy reporter. */
int gta4l_emmc_block_partobs_select(int token_present, int token_value,
    int duplicate_tokens, int block_selected, int speed_selected);

/* Select the orthogonal GPT-to-IOMedia comparator. The token is accepted
 * only when exactly one block mode 1/3 token is selected, the token value is
 * exactly 1, the token is not duplicated and the N8 count observation is not
 * selected in the same boot. */
int gta4l_emmc_block_partcmp_select(int token_present, int token_value,
    int duplicate_tokens, int block_selected, int partobs_selected,
    int speed_selected);

/* Select the orthogonal read-only IOMedia content qualification. The token
 * is accepted only when exactly one block mode 1/3 token is selected, the
 * value is exactly 1, the token is not duplicated and neither partition
 * observation is selected in the same boot. */
int gta4l_emmc_block_partread_select(int token_present, int token_value,
    int duplicate_tokens, int block_selected, int partobs_selected,
    int partcmp_selected, int speed_selected);

/* Select the orthogonal read-only unaligned IOMedia qualification. The token
 * is accepted only when exactly one block mode 1/3 token is selected, the
 * value is exactly 1, the token is not duplicated and none of the other
 * partition/read instruments is selected in the same boot. */
int gta4l_emmc_block_deblock_select(int token_present, int token_value,
    int duplicate_tokens, int block_selected, int partobs_selected,
    int partcmp_selected, int partread_selected, int speed_selected);

/* Select the deterministic breakup qualification. The token is accepted only
 * when exactly one block mode 1/3 token is selected, the value is exactly 1,
 * the token is not duplicated and none of the other partition/read
 * instruments (including deblock) is selected in the same boot. */
int gta4l_emmc_block_breakup_select(int token_present, int token_value,
    int duplicate_tokens, int block_selected, int partobs_selected,
    int partcmp_selected, int partread_selected, int deblock_selected,
    int speed_selected);

/* Select the bounded aligned read sweep. The token is accepted only when
 * exactly one block mode 1/3 token is selected, the value is exactly 1, the
 * token is not duplicated and none of the other partition/read instruments
 * (including deblock and breakup) is selected in the same boot. */
int gta4l_emmc_block_sweep_select(int token_present, int token_value,
    int duplicate_tokens, int block_selected, int partobs_selected,
    int partcmp_selected, int partread_selected, int deblock_selected,
    int breakup_selected, int speed_selected);

/* Select the single-window read-only consumer. The token is accepted only
 * when exactly one gta4l-emmc-block=3 token is selected, the value is
 * exactly 1, the token is not duplicated and none of the other
 * partition/read instruments is selected in the same boot. A block mode 1
 * token is refused because the consumer exercises the multi-block path. */
int gta4l_emmc_block_consume_select(int token_present, int token_value,
    int duplicate_tokens, int block_selected, int block_value,
    int partobs_selected, int partcmp_selected, int partread_selected,
    int deblock_selected, int breakup_selected, int sweep_selected,
    int speed_selected);

/* Select the opt-in staged 4-bit SDR width publication. The token is
 * accepted only when exactly one gta4l-emmc-block=3 token is selected, the
 * value is exactly 4, the token is not duplicated and none of the other
 * partition/read/consumer instruments is selected in the same boot. A block
 * mode 1 token is refused because the width case uses the two-block CMD18
 * path. */
int gta4l_emmc_block_width_select(int token_present, int token_value,
    int duplicate_tokens, int block_selected, int block_value,
    int partobs_selected, int partcmp_selected, int partread_selected,
    int deblock_selected, int breakup_selected, int sweep_selected,
    int consume_selected, int speed_selected);

/* Select the opt-in sustained 4-bit published-media qualification. The token
 * is accepted only when exactly one gta4l-emmc-block=3 token is selected, the
 * value is exactly 1, the token is not duplicated and none of the other
 * partition/read/consumer/width instruments is selected in the same boot. */
int gta4l_emmc_block_widthhold_select(int token_present, int token_value,
    int duplicate_tokens, int block_selected, int block_value,
    int partobs_selected, int partcmp_selected, int partread_selected,
    int deblock_selected, int breakup_selected, int sweep_selected,
    int consume_selected, int width_selected, int speed_selected);

/* Select the opt-in bounded published-media read qualification. The token is
 * accepted only when exactly one gta4l-emmc-block=3 token is selected, the
 * value is exactly 1, the token is not duplicated and none of the other
 * partition/read/consumer/width instruments is selected in the same boot. */
int gta4l_emmc_block_widthpub_select(int token_present, int token_value,
    int duplicate_tokens, int block_selected, int block_value,
    int partobs_selected, int partcmp_selected, int partread_selected,
    int deblock_selected, int breakup_selected, int sweep_selected,
    int consume_selected, int width_selected, int widthhold_selected,
    int speed_selected);

/* Select the opt-in staged S1 speed qualification. The token is accepted
 * only when exactly one gta4l-emmc-block=3 token is selected, the value is
 * exactly 1, the token is not duplicated and none of the partition, read,
 * consumer or width instruments is selected in the same boot. */
int gta4l_emmc_block_speed_select(int token_present, int token_value,
    int duplicate_tokens, int block_selected, int block_value,
    int partobs_selected, int partcmp_selected, int partread_selected,
    int deblock_selected, int breakup_selected, int sweep_selected,
    int consume_selected, int width_selected, int widthhold_selected,
    int widthpub_selected);

/* Select the opt-in S2 sustained bulk qualification. The token is accepted
 * only when exactly one gta4l-emmc-block=3 token is selected, the value is
 * exactly 1, the token is not duplicated and none of the partition, read,
 * consumer, width or S1 speed instruments is selected in the same boot. */
int gta4l_emmc_block_bulk_select(int token_present, int token_value,
    int duplicate_tokens, int block_selected, int block_value,
    int partobs_selected, int partcmp_selected, int partread_selected,
    int deblock_selected, int breakup_selected, int sweep_selected,
    int consume_selected, int width_selected, int widthhold_selected,
    int widthpub_selected, int speed_selected);

/* Select the ADMA2 sub-mode. Valid only with exactly one block=3 token, the
 * bulk token selected and no other diagnostic selector. */
int gta4l_emmc_block_dma_select(int token_present, int token_value,
    int duplicate_tokens, int block_selected, int block_value,
    int bulk_selected, int windows_selected, int partobs_selected,
    int partcmp_selected,
    int partread_selected, int deblock_selected, int breakup_selected,
    int sweep_selected, int consume_selected, int width_selected,
    int widthhold_selected, int widthpub_selected, int speed_selected);

/* Select the S3 live held-terminal rung. Valid only with exactly one
 * block=3 token, the bulk and DMA tokens selected, value 1 and no speed,
 * widthhold or widthpub selector. */
int gta4l_emmc_block_live_select(int token_present, int token_value,
    int duplicate_tokens, int slow_present, int slow_value,
    int slow_duplicate, int block_selected, int block_value,
    int bulk_selected, int bulk_value, int dma_selected, int dma_value,
    int speed_selected, int widthhold_selected, int widthpub_selected);

/* Return the media-block-aligned byte count to request for the verify
 * table load at `offset`, or 0 when the object is exhausted. Requests are
 * capped at the 32 KiB window chunk and rounded up to the 512-byte media
 * block; the manifest parser guarantees the padding lies inside the
 * image. */
uint32_t gta4l_emmc_block_verify_request_bytes(uint64_t object_bytes,
    uint64_t offset);

/* Return the absolute media LBA of a verify table chunk. The object
 * offset is relative to the userdata image, which starts at the live
 * userdata partition base passed as userdata_base_bytes. The manifest parser
 * requires 4 KiB objects and the loader uses 512-byte-multiple chunks, so the
 * result is exact. */
uint64_t gta4l_emmc_block_verify_lba(uint64_t userdata_base_bytes,
    uint64_t object_offset, uint64_t offset);

/* One verified 4096-byte span of a window. The final span of an image
 * whose size is not a 4096 multiple is shorter (the OS window ends 1,536
 * bytes into its last policy block). */
struct gta4l_emmc_block_verify_span {
	uint64_t start;
	uint32_t bytes;
};

#define GTA4L_EMMC_BLOCK_VERIFY_MAX_SPANS 9u

/* Enumerate the spans covering [start, end) of a window. Returns the
 * span count, or 0 when the range is empty/outside the image or needs
 * more than max_spans. */
uint32_t gta4l_emmc_block_verify_spans(uint64_t image_bytes,
    uint64_t start, uint64_t end,
    struct gta4l_emmc_block_verify_span *spans, uint32_t max_spans);

/* Select the S5 lifetime root rung. Valid only with exactly one block=3
 * token, the windows, verify and DMA tokens, value 1, and no other
 * diagnostic selector. */
int gta4l_emmc_block_root_select(int token_present, int token_value,
    int duplicate_tokens, int block_selected, int block_value,
    int windows_selected, int verify_selected, int dma_selected,
    int other_selected);

/* Select the S5d″ verified-read report rung. Valid only with exactly one
 * block=3 token, the windows, verify and DMA tokens, value 1, no root
 * token and no other diagnostic selector. */
int gta4l_emmc_block_vread_select(int token_present, int token_value,
    int duplicate_tokens, int block_selected, int block_value,
    int windows_selected, int verify_selected, int dma_selected,
    int root_selected, int other_selected);

/* Select the S4 windows rung. Valid only with exactly one block=3 token,
 * value 1, and no other mode token. */
int gta4l_emmc_block_windows_select(int token_present, int token_value,
    int duplicate_tokens, int block_selected, int block_value,
    int other_selected);

/* Select the live-only force-slow sub-mode. Accepted only when live is
 * exactly ON and the value is 1. */
int gta4l_emmc_block_slow_select(int token_present, int token_value,
    int duplicate_tokens, int live_selected);

/* Build a 32-bit ADMA2 descriptor table from one contiguous buffer and
 * return the entry count, or 0 on a bad range/table. The caller owns the
 * page-aligned table and has already validated the 32-bit physical range. */
uint32_t gta4l_emmc_block_adma_build(uint8_t *table, uint32_t table_bytes,
    uint32_t address, uint32_t length, uint32_t max_entry_bytes);

/* Derive the region-relative start block of one S2 bulk window. Windows
 * 0..63 are chunk-aligned and spread evenly over the region; windows 64..79
 * come from a xorshift32 sequence seeded with GTA4L_EMMC_BLOCK_BULK_SEED and
 * are forced off a chunk boundary. The mapping is pure so the host can
 * recompute every offset from the seed printed in the report. */
int gta4l_emmc_block_bulk_window(uint32_t index, uint64_t *start_block);

/* B10.2 pure gate helpers. `match` applies the SMR VALID bit and the
 * 16-bit mask to one stream ID; `decide` maps sCR0, the matched S2CR value
 * and the match flag to one of the SMMU_DECISION_* values. Both are pure
 * so the host can exercise every decision row without MMIO. */
int gta4l_emmc_block_smmu_match(uint32_t stream, uint32_t smr);
uint32_t gta4l_emmc_block_smmu_decide(uint32_t scr0, uint32_t s2cr,
    int matched);

/* B10.7 read-only context-bank census. The adapter reads CBAR/CBA2R and
 * the context-bank state, then this pure function refines a translate
 * verdict. `cb_off` is the only value that permits DMA: TYPE must be
 * S1_TRANS_S2_BYPASS, SCTLR.M must be clear, and both the global and this
 * bank's fault registers must be zero. Every other value is a skip. */
struct gta4l_emmc_block_smmu_cb_state {
	uint32_t cbar;
	uint32_t cba2r;
	uint32_t sctlr;
	uint32_t tcr;
	uint32_t tcr2;
	uint32_t mair0;
	uint32_t fsr;
	uint32_t fsynr0;
	uint64_t ttbr0;
	uint64_t far;
};

uint32_t gta4l_emmc_block_smmu_decide_cb(uint32_t matches,
    uint32_t layout_valid, uint32_t gfsr,
    const struct gta4l_emmc_block_smmu_cb_state *state);

/* PARTMAP reason codes (section 4.6 of the N9.1 design). */
#define GTA4L_EMMC_BLOCK_PARTMAP_REASON_NONE 0u
#define GTA4L_EMMC_BLOCK_PARTMAP_REASON_PMBR 1u
#define GTA4L_EMMC_BLOCK_PARTMAP_REASON_HEADER 2u
#define GTA4L_EMMC_BLOCK_PARTMAP_REASON_ARRAY 3u
#define GTA4L_EMMC_BLOCK_PARTMAP_REASON_BACKUP_HEADER 4u
#define GTA4L_EMMC_BLOCK_PARTMAP_REASON_BACKUP_ARRAY 5u
#define GTA4L_EMMC_BLOCK_PARTMAP_REASON_DISAGREE 6u
#define GTA4L_EMMC_BLOCK_PARTMAP_REASON_ENTRY 7u
#define GTA4L_EMMC_BLOCK_PARTMAP_REASON_READ 8u
#define GTA4L_EMMC_BLOCK_PARTMAP_REASON_BUDGET 9u
#define GTA4L_EMMC_BLOCK_PARTMAP_REASON_MEDIA 10u
#define GTA4L_EMMC_BLOCK_PARTMAP_REASON_MISMATCH 11u
#define GTA4L_EMMC_BLOCK_PARTMAP_REASON_CHANGING 12u
#define GTA4L_EMMC_BLOCK_PARTMAP_REASON_CANCELLED 13u

/* PARTREAD reason codes. The first failing case latches the reason; the
 * counters keep every case that ran. */
#define GTA4L_EMMC_BLOCK_PARTREAD_REASON_NONE 0u
#define GTA4L_EMMC_BLOCK_PARTREAD_REASON_MEDIA 1u
#define GTA4L_EMMC_BLOCK_PARTREAD_REASON_PART 2u
#define GTA4L_EMMC_BLOCK_PARTREAD_REASON_OPEN 3u
#define GTA4L_EMMC_BLOCK_PARTREAD_REASON_DESC 4u
#define GTA4L_EMMC_BLOCK_PARTREAD_REASON_READ 5u
#define GTA4L_EMMC_BLOCK_PARTREAD_REASON_SHORT 6u
#define GTA4L_EMMC_BLOCK_PARTREAD_REASON_HASH 7u
#define GTA4L_EMMC_BLOCK_PARTREAD_REASON_BUDGET 8u
#define GTA4L_EMMC_BLOCK_PARTREAD_REASON_CANCEL 9u
#define GTA4L_EMMC_BLOCK_PARTREAD_REASON_ARG 10u

#define GTA4L_EMMC_BLOCK_PARTREAD_TARGET_WHOLE 0u
#define GTA4L_EMMC_BLOCK_PARTREAD_TARGET_BOOT 1u

/* One pinned read. target selects the whole media or the boot partition
 * media; from_end_blocks, when nonzero, makes the whole-media offset relative
 * to the reported capacity. expected is the SHA-256 of the exact bytes. */
struct gta4l_emmc_block_partread_case {
	uint32_t target;
	uint32_t blocks;
	uint32_t from_end_blocks;
	uint64_t offset;
	uint8_t expected[32];
};

uint32_t gta4l_emmc_block_partread_case_count(void);
const struct gta4l_emmc_block_partread_case *
gta4l_emmc_block_partread_case_at(uint32_t index);
#ifdef GTA4L_EMMC_BLOCK_HOST_TEST
struct gta4l_emmc_block_partread_case *
gta4l_emmc_block_partread_case_mutable(uint32_t index);
#endif

/* DEBLOCK reason codes. The first failing case latches the reason; the
 * counters keep every case that ran. */
#define GTA4L_EMMC_BLOCK_DEBLOCK_REASON_NONE 0u
#define GTA4L_EMMC_BLOCK_DEBLOCK_REASON_MEDIA 1u
#define GTA4L_EMMC_BLOCK_DEBLOCK_REASON_PART 2u
#define GTA4L_EMMC_BLOCK_DEBLOCK_REASON_OPEN 3u
#define GTA4L_EMMC_BLOCK_DEBLOCK_REASON_DESC 4u
#define GTA4L_EMMC_BLOCK_DEBLOCK_REASON_READ 5u
#define GTA4L_EMMC_BLOCK_DEBLOCK_REASON_SHORT 6u
#define GTA4L_EMMC_BLOCK_DEBLOCK_REASON_HASH 7u
#define GTA4L_EMMC_BLOCK_DEBLOCK_REASON_BUDGET 8u
#define GTA4L_EMMC_BLOCK_DEBLOCK_REASON_CANCEL 9u
#define GTA4L_EMMC_BLOCK_DEBLOCK_REASON_ARG 10u

#define GTA4L_EMMC_BLOCK_DEBLOCK_TARGET_WHOLE 0u
#define GTA4L_EMMC_BLOCK_DEBLOCK_TARGET_BOOT 1u

/* One pinned unaligned read. target selects the whole media or the boot
 * partition media; start and length are byte quantities relative to that
 * media. expected is the SHA-256 of the exact requested bytes. */
struct gta4l_emmc_block_deblock_case {
	uint32_t target;
	uint32_t length;
	uint64_t start;
	uint8_t expected[32];
};

uint32_t gta4l_emmc_block_deblock_case_count(void);
const struct gta4l_emmc_block_deblock_case *
gta4l_emmc_block_deblock_case_at(uint32_t index);
#ifdef GTA4L_EMMC_BLOCK_HOST_TEST
struct gta4l_emmc_block_deblock_case *
gta4l_emmc_block_deblock_case_mutable(uint32_t index);
#endif

/* BREAKUP reason codes. The first failing case latches the reason; later
 * read/short/hash/descriptor/split/order failures keep the counters. */
#define GTA4L_EMMC_BLOCK_BREAKUP_REASON_NONE 0u
#define GTA4L_EMMC_BLOCK_BREAKUP_REASON_MEDIA 1u
#define GTA4L_EMMC_BLOCK_BREAKUP_REASON_PART 2u
#define GTA4L_EMMC_BLOCK_BREAKUP_REASON_OPEN 3u
#define GTA4L_EMMC_BLOCK_BREAKUP_REASON_DESC 4u
#define GTA4L_EMMC_BLOCK_BREAKUP_REASON_READ 5u
#define GTA4L_EMMC_BLOCK_BREAKUP_REASON_SHORT 6u
#define GTA4L_EMMC_BLOCK_BREAKUP_REASON_HASH 7u
#define GTA4L_EMMC_BLOCK_BREAKUP_REASON_BUDGET 8u
#define GTA4L_EMMC_BLOCK_BREAKUP_REASON_CANCEL 9u
#define GTA4L_EMMC_BLOCK_BREAKUP_REASON_ARG 10u
#define GTA4L_EMMC_BLOCK_BREAKUP_REASON_SPLIT 11u
#define GTA4L_EMMC_BLOCK_BREAKUP_REASON_ORDER 12u
#define GTA4L_EMMC_BLOCK_BREAKUP_REASON_FOREIGN 13u

#define GTA4L_EMMC_BLOCK_BREAKUP_TARGET_WHOLE 0u
#define GTA4L_EMMC_BLOCK_BREAKUP_TARGET_BOOT 1u

/* One pinned breakup read. start and length are byte quantities relative to
 * the target media; span is the deblocker-aligned byte count and blocks,
 * subrequests and max_blocks are the expected decomposition. expected is the
 * SHA-256 of the exact requested bytes. */
struct gta4l_emmc_block_breakup_case {
	uint32_t target;
	uint64_t start;
	uint32_t length;
	uint32_t span;
	uint32_t blocks;
	uint32_t subrequests;
	uint32_t max_blocks;
	uint8_t expected[32];
};

uint32_t gta4l_emmc_block_breakup_case_count(void);
const struct gta4l_emmc_block_breakup_case *
gta4l_emmc_block_breakup_case_at(uint32_t index);
#ifdef GTA4L_EMMC_BLOCK_HOST_TEST
struct gta4l_emmc_block_breakup_case *
gta4l_emmc_block_breakup_case_mutable(uint32_t index);
#endif

/* Derive and bound-check one breakup case's aligned span and expected
 * decomposition. Returns 0 on success and fills every output. */
int gta4l_emmc_block_breakup_geometry(uint64_t start, uint32_t length,
    uint32_t *span, uint32_t *blocks, uint32_t *subrequests,
    uint32_t *max_blocks);

/* SWEEP reason codes. Codes 0-13 reuse the breakup mapping; 14 and 15 are
 * sweep-only. The first failing case latches the reason; later read, short,
 * descriptor, mismatch, split or order failures keep the counters. */
#define GTA4L_EMMC_BLOCK_SWEEP_REASON_NONE 0u
#define GTA4L_EMMC_BLOCK_SWEEP_REASON_MEDIA 1u
#define GTA4L_EMMC_BLOCK_SWEEP_REASON_PART 2u
#define GTA4L_EMMC_BLOCK_SWEEP_REASON_OPEN 3u
#define GTA4L_EMMC_BLOCK_SWEEP_REASON_DESC 4u
#define GTA4L_EMMC_BLOCK_SWEEP_REASON_READ 5u
#define GTA4L_EMMC_BLOCK_SWEEP_REASON_SHORT 6u
#define GTA4L_EMMC_BLOCK_SWEEP_REASON_HASH 7u
#define GTA4L_EMMC_BLOCK_SWEEP_REASON_BUDGET 8u
#define GTA4L_EMMC_BLOCK_SWEEP_REASON_CANCEL 9u
#define GTA4L_EMMC_BLOCK_SWEEP_REASON_ARG 10u
#define GTA4L_EMMC_BLOCK_SWEEP_REASON_SPLIT 11u
#define GTA4L_EMMC_BLOCK_SWEEP_REASON_ORDER 12u
#define GTA4L_EMMC_BLOCK_SWEEP_REASON_FOREIGN 13u
#define GTA4L_EMMC_BLOCK_SWEEP_REASON_MISMATCH 14u
#define GTA4L_EMMC_BLOCK_SWEEP_REASON_REF 15u

/* CONSUME reason codes. The first failure latches the reason and suppresses
 * suffix I/O. HASH is reserved for the option B compiled comparison; option
 * A compares the observed digest on the host after the run. CLOSE is a host
 * accounting guard. */
#define GTA4L_EMMC_BLOCK_CONSUME_REASON_NONE 0u
#define GTA4L_EMMC_BLOCK_CONSUME_REASON_MEDIA 1u
#define GTA4L_EMMC_BLOCK_CONSUME_REASON_PART 2u
#define GTA4L_EMMC_BLOCK_CONSUME_REASON_OPEN 3u
#define GTA4L_EMMC_BLOCK_CONSUME_REASON_ALLOC 4u
#define GTA4L_EMMC_BLOCK_CONSUME_REASON_DESC 5u
#define GTA4L_EMMC_BLOCK_CONSUME_REASON_READ 6u
#define GTA4L_EMMC_BLOCK_CONSUME_REASON_SHORT 7u
#define GTA4L_EMMC_BLOCK_CONSUME_REASON_HASH 8u
#define GTA4L_EMMC_BLOCK_CONSUME_REASON_BUDGET 9u
#define GTA4L_EMMC_BLOCK_CONSUME_REASON_CANCEL 10u
#define GTA4L_EMMC_BLOCK_CONSUME_REASON_ARG 11u
#define GTA4L_EMMC_BLOCK_CONSUME_REASON_ORDER 12u
#define GTA4L_EMMC_BLOCK_CONSUME_REASON_FOREIGN 13u
#define GTA4L_EMMC_BLOCK_CONSUME_REASON_CLIENT 14u
#define GTA4L_EMMC_BLOCK_CONSUME_REASON_CLOSE 15u

/* WIDTH reason and first-failure stage codes. The same code is the summary
 * reason and the WIDTHFAIL stage: the first failing stage latches and no
 * later stage overwrites it. */
#define GTA4L_EMMC_BLOCK_WIDTH_REASON_NONE 0u
#define GTA4L_EMMC_BLOCK_WIDTH_REASON_BASELINE 1u
#define GTA4L_EMMC_BLOCK_WIDTH_REASON_PREREAD 2u
#define GTA4L_EMMC_BLOCK_WIDTH_REASON_SWITCH 3u
#define GTA4L_EMMC_BLOCK_WIDTH_REASON_READ 4u
#define GTA4L_EMMC_BLOCK_WIDTH_REASON_MATCH 5u
#define GTA4L_EMMC_BLOCK_WIDTH_REASON_REVERT 6u
#define GTA4L_EMMC_BLOCK_WIDTH_REASON_CANCEL 7u
#define GTA4L_EMMC_BLOCK_WIDTH_REASON_GATE 8u

/* WIDTHHOLD reason and first-failure stage codes. This is a separate
 * namespace and report field from the N10.16 WIDTH codes; numeric overlap is
 * not a conflict and a widthhold code is never read as a width code. */
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE 0u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_BASELINE 1u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_PREREAD 2u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_SWITCH 3u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_MEDIA 4u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_PART 5u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_OPEN 6u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_ARG 7u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_DESC 8u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_READ 9u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_SHORT 10u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_MATCH 11u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_ORDER 12u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_FOREIGN 13u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_BUDGET 14u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_CANCEL 15u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_GATE 16u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_REVERT 17u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_BASE4 18u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_ADVERT 19u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_THREAD 20u
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_ALLOC 21u

/* WIDTHPUB reuses the widthhold engine and therefore its numeric reason and
 * stage space. The aliases keep widthpub code and tests explicit without
 * creating a second, drifting table. A widthpub reason is only ever printed
 * on a WIDTHPUB line. */
#define GTA4L_EMMC_BLOCK_WIDTHPUB_REASON_NONE \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE
#define GTA4L_EMMC_BLOCK_WIDTHPUB_REASON_BASELINE \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_BASELINE
#define GTA4L_EMMC_BLOCK_WIDTHPUB_REASON_PREREAD \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_PREREAD
#define GTA4L_EMMC_BLOCK_WIDTHPUB_REASON_SWITCH \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_SWITCH
#define GTA4L_EMMC_BLOCK_WIDTHPUB_REASON_MEDIA \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_MEDIA
#define GTA4L_EMMC_BLOCK_WIDTHPUB_REASON_PART \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_PART
#define GTA4L_EMMC_BLOCK_WIDTHPUB_REASON_OPEN \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_OPEN
#define GTA4L_EMMC_BLOCK_WIDTHPUB_REASON_ARG \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_ARG
#define GTA4L_EMMC_BLOCK_WIDTHPUB_REASON_DESC \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_DESC
#define GTA4L_EMMC_BLOCK_WIDTHPUB_REASON_READ \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_READ
#define GTA4L_EMMC_BLOCK_WIDTHPUB_REASON_SHORT \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_SHORT
#define GTA4L_EMMC_BLOCK_WIDTHPUB_REASON_MATCH \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_MATCH
#define GTA4L_EMMC_BLOCK_WIDTHPUB_REASON_ORDER \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_ORDER
#define GTA4L_EMMC_BLOCK_WIDTHPUB_REASON_FOREIGN \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_FOREIGN
#define GTA4L_EMMC_BLOCK_WIDTHPUB_REASON_BUDGET \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_BUDGET
#define GTA4L_EMMC_BLOCK_WIDTHPUB_REASON_CANCEL \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_CANCEL
#define GTA4L_EMMC_BLOCK_WIDTHPUB_REASON_GATE \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_GATE
#define GTA4L_EMMC_BLOCK_WIDTHPUB_REASON_REVERT \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_REVERT
#define GTA4L_EMMC_BLOCK_WIDTHPUB_REASON_BASE4 \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_BASE4
#define GTA4L_EMMC_BLOCK_WIDTHPUB_REASON_ADVERT \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_ADVERT
#define GTA4L_EMMC_BLOCK_WIDTHPUB_REASON_THREAD \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_THREAD
#define GTA4L_EMMC_BLOCK_WIDTHPUB_REASON_ALLOC \
	GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_ALLOC

/* WIDTHHOLD BOOT-partition qualification diagnostics. The first failing
 * category is latched with reason PART and printed in the summary; zero
 * means no PART failure was latched. The bits never carry a raw Content
 * string, GUID or label. */
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_PART_NOTFOUND (1u << 0)
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_PART_DUPLICATE (1u << 1)
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_PART_SIZE (1u << 2)
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_PART_BASE (1u << 3)
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_PART_WRITABLE (1u << 4)
#define GTA4L_EMMC_BLOCK_WIDTHHOLD_PART_CONTENT (1u << 5)

#define GTA4L_EMMC_BLOCK_CONSUME_TARGET_BOOT 1u

/* Validate the fixed consumer window against the discovered BOOT size. The
 * window is offset 0, 1,024 bytes, whole 512-byte blocks, and entirely
 * inside the partition. Returns 0 on success. */
int gta4l_emmc_block_consume_validate(uint64_t start, uint32_t length,
    uint64_t boot_size);

#define GTA4L_EMMC_BLOCK_SWEEP_TARGET_WHOLE 0u
#define GTA4L_EMMC_BLOCK_SWEEP_TARGET_BOOT 1u

/* One bounded aligned sweep case. start is a byte offset relative to the
 * target media; runtime entries derive start from the discovered
 * boot-partition block count and set the runtime flag. expected is the
 * pinned SHA-256 of the anchor bytes and zero for a runtime window. */
struct gta4l_emmc_block_sweep_case {
	uint32_t target;
	uint32_t runtime;
	uint64_t start;
	uint32_t length;
	uint32_t span;
	uint32_t blocks;
	uint32_t subrequests;
	uint32_t max_blocks;
	uint8_t expected[32];
};

uint32_t gta4l_emmc_block_sweep_case_count(void);
const struct gta4l_emmc_block_sweep_case *
gta4l_emmc_block_sweep_case_at(uint32_t index);
#ifdef GTA4L_EMMC_BLOCK_HOST_TEST
struct gta4l_emmc_block_sweep_case *
gta4l_emmc_block_sweep_case_mutable(uint32_t index);
#endif

/* Derive one runtime window's start block from the boot-partition block
 * count. This is the pure production recipe; the host test exercises it with
 * a different capacity to prove the starts change. Returns 0 on success. */
int gta4l_emmc_block_sweep_derive(uint32_t runtime_index,
    uint32_t window_blocks, uint32_t capacity_blocks,
    uint64_t *start_block);

/* Validate one sweep case against the discovered boot-partition geometry.
 * start is the byte offset the caller will use: pinned for anchors, derived
 * for runtime windows. Returns 0 on success. */
int gta4l_emmc_block_sweep_validate(
    const struct gta4l_emmc_block_sweep_case *item, uint64_t start,
    uint32_t capacity_blocks, uint64_t boot_base_bytes);

/* PARTMAP comparator read-detail states. The detail records the most recent
 * comparator media read while no failure has been observed; the first error
 * or short transfer freezes the fields on that request. */
#define GTA4L_EMMC_BLOCK_PARTMAP_READ_NONE 0u
#define GTA4L_EMMC_BLOCK_PARTMAP_READ_FLIGHT 1u
#define GTA4L_EMMC_BLOCK_PARTMAP_READ_ERROR 2u
#define GTA4L_EMMC_BLOCK_PARTMAP_READ_SHORT 3u
#define GTA4L_EMMC_BLOCK_PARTMAP_READ_FULL 4u

#define GTA4L_EMMC_BLOCK_PARTMAP_NAME_BYTES 36u

struct gta4l_emmc_block_partmap_media {
	uint64_t base;
	uint64_t size;
	/* GPT entry name, UTF-16 to ASCII, NUL terminated. Empty when the
	 * entry carries no name. */
	char name[GTA4L_EMMC_BLOCK_PARTMAP_NAME_BYTES];
};

struct gta4l_emmc_block_gpt {
	uint32_t slots;
	uint32_t used;
	uint32_t first_usable;
	uint32_t last_usable;
	uint32_t pmbr;
	uint32_t hdr;
	uint32_t arr;
	uint32_t bak;
	uint32_t xcheck;
	uint32_t reason;
	uint32_t entry_size;
	uint32_t entry_crc;
	uint64_t disk_guid_low;
	uint64_t disk_guid_high;
	struct gta4l_emmc_block_partmap_media
	    entry[GTA4L_EMMC_BLOCK_PARTMAP_MAX_SLOTS];
};

/* EFI-style reflected CRC32 (polynomial 0xEDB88320, seed and final xor
 * 0xFFFFFFFF), independent of the Linux reference implementation. */
uint32_t gta4l_emmc_block_crc32(const uint8_t *data, uint32_t length);

/* Validate one header for the expected copy and return the bounded
 * entry-array location and slot count. Returns 1 on success. */
int gta4l_emmc_block_gpt_geometry(const uint8_t *header,
    uint32_t capacity_blocks, int primary, uint64_t *entry_lba,
    uint32_t *slots);

/* Validate the protective MBR, the primary header and the primary entry
 * array. Returns 1 when all three pass, 0 on the first failure with
 * gpt->reason set and the stage flags updated. The populated entries are
 * normalized to (base_bytes, size_bytes) and sorted by (base, size). */
int gta4l_emmc_block_gpt_primary(const uint8_t *pmbr,
    const uint8_t *header, const uint8_t *array, uint32_t capacity_blocks,
    struct gta4l_emmc_block_gpt *gpt);

/* Validate the backup header and array with the same rules, then require the
 * header fields and the normalized populated set to equal the primary's.
 * `backup` is scratch space; the stage flags and reason are updated on
 * `gpt`. Returns 1 only when both copies are valid and agree. */
int gta4l_emmc_block_gpt_backup(const uint8_t *header,
    const uint8_t *array, uint32_t capacity_blocks,
    struct gta4l_emmc_block_gpt *gpt,
    struct gta4l_emmc_block_gpt *backup);

/* Normalized media tuple check: nonzero size, sector alignment and a range
 * inside the whole media. Returns 0 when valid. */
int gta4l_emmc_block_partmap_media_check(uint64_t base, uint64_t size,
    uint64_t whole_size);

/* Find the single validated GPT entry called `name`. Returns 1 and fills
 * `match` when exactly one entry matches; returns 0 when none or more than
 * one do. The caller applies the geometry and position rules. */
int gta4l_emmc_block_gpt_find_named(
    const struct gta4l_emmc_block_gpt *gpt, const char *name,
    struct gta4l_emmc_block_partmap_media *match, uint32_t *count);

/* Sort the media tuples by (base, size) and compare them with the sorted
 * validated GPT set as exact multisets. Returns 1 on equality. missing and
 * extra count tuples without a counterpart; dup counts duplicate media
 * tuples beyond the first occurrence. */
int gta4l_emmc_block_partmap_compare(
    const struct gta4l_emmc_block_gpt *gpt,
    struct gta4l_emmc_block_partmap_media *media, uint32_t media_count,
    uint32_t *missing, uint32_t *extra, uint32_t *dup);

/* Pre-validate a request before the adapter takes the controller lock. The
 * request helper repeats the checks; this mapping is what gives the caller
 * distinct IOReturn values. */
enum gta4l_emmc_block_request_result gta4l_emmc_block_request_check(
    uint32_t capacity_blocks, uint64_t block, uint64_t nblks,
    uint64_t buffer_bytes, uint32_t direction, uint8_t online);

/* Same-boot baseline and media-path comparison sum. This is the probe's
 * per-sector accumulator (sum = sum * 31 + byte), not a cryptographic hash. */
uint32_t gta4l_emmc_block_sum(const uint8_t *data, uint32_t length);

/* Expected GPT entry count from the protective header in sector 1. Returns
 * zero when the header is absent or malformed; a zero result is not proof
 * that no partition media will appear. */
uint32_t gta4l_emmc_block_gpt_entries(const uint8_t *sector, uint32_t length);

/* Whole-media geometry check. Returns zero on a match. */
int gta4l_emmc_block_media_check(uint64_t base, uint64_t size,
    uint32_t capacity_blocks, int whole, int writable);

/* Parse and validate one SHNGROOT header. Returns 1 for a complete valid
 * manifest and zero otherwise; `manifest->reason` carries the first
 * failure. `partition_bytes` bounds image_bytes to the userdata partition. */
uint32_t gta4l_emmc_block_windows_parse(const uint8_t *header,
    uint32_t length, uint64_t partition_bytes,
    struct gta4l_emmc_block_manifest *manifest);

/* Order the publication plan for a valid manifest: SystemOS first, any
 * other windows next, OS last. Returns 1 and fills `order`/`count`, or
 * zero when OS and SystemOS are not both present. */
uint32_t gta4l_emmc_block_windows_plan(
    const struct gta4l_emmc_block_manifest *manifest,
    uint32_t order[GTA4L_EMMC_BLOCK_WINDOWS_MAX], uint32_t *count);

/* Format the bounded P5 report. Returns the number of bytes written without
 * the terminator, or zero when the buffer is too small. */
uint32_t gta4l_emmc_block_report_format(char *buffer, uint32_t size,
    const struct gta4l_emmc_block_report *report);

#ifdef __cplusplus
}
#endif

#endif /* GTA4L_EMMC_BLOCK_H */
