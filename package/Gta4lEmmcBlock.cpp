// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// gta4l read-only IOBlockStorageDevice adapter.
//
// The adapter is intentionally thin: the portable request helper owns
// validation, the per-block loop, the bounce buffer and the counters; the
// policy header owns boot-argument selection, geometry checks and the bounded
// report format. This file owns the IOKit lifecycle, the controller lock, the
// descriptor copy and the single report thread.

#ifdef GTA4L_EMMC_BLOCK_HOST_TEST
#include "Gta4lEmmcBlockTestSupport.h"
#else
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOBlockStorageDriver.h>
#include <IOKit/storage/IOGUIDPartitionScheme.h>
#include <IOKit/storage/IOMedia.h>
#include <IOKit/storage/IOPartitionScheme.h>
#include <IOKit/storage/IOStorage.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <kern/debug.h>
#include <sys/proc.h>
#ifndef GTA4L_EMMC_BLOCK_HOST_TEST
#include <sys/msgbuf.h>
#endif
#endif

#include <stdint.h>
#include <string.h>

#include "Gta4lEmmcStore.h"
#include "Gta4lLogRing.h"
#include "Gta4lTouchFirmware.h"
#include "Gta4lTouchVendor.h"

static void gta4l_window_parent(const char *label, uint64_t lba,
    uint32_t nblks, int verify, int error);

#if defined(GTA4L_EMMC_BLOCK_VERIFY) && GTA4L_EMMC_BLOCK_VERIFY && \
    !defined(GTA4L_EMMC_BLOCK_HOST_TEST)
#include <libkern/crypto/sha2.h>
#include "verified_root.h"
#include "Gta4lEmmcBlockPolicies.h"
extern "C" const struct vr_crypto vr_xnu_crypto;
#define GTA4L_EMMC_BLOCK_VERIFY_BUILT 1
#elif defined(GTA4L_EMMC_BLOCK_HOST_TEST) && \
    defined(GTA4L_EMMC_BLOCK_HOST_VERIFY) && GTA4L_EMMC_BLOCK_HOST_VERIFY
#include "Gta4lEmmcBlockHostSha384.h"
#include "verified_root.h"
#include "Gta4lEmmcBlockPolicies.h"
extern "C" const struct vr_crypto vr_xnu_crypto;
#define GTA4L_EMMC_BLOCK_VERIFY_BUILT 1
#else
#define GTA4L_EMMC_BLOCK_VERIFY_BUILT 0
#endif

#if defined(GTA4L_EMMC_BLOCK_HOST_TEST) && GTA4L_EMMC_BLOCK_VERIFY_BUILT
#define GTA4L_VERIFY_IMAGE_BYTES(index) \
	(gta4l_test.verify_image_bytes[(index)])
#define GTA4L_VERIFY_TABLE_BYTES(index) \
	(gta4l_test.verify_table_bytes[(index)])
#else
#ifndef GTA4L_EMMC_BLOCK_VERIFY_OS_IMAGE_BYTES
#define GTA4L_EMMC_BLOCK_VERIFY_OS_IMAGE_BYTES 6077580800ull
#endif
#ifndef GTA4L_EMMC_BLOCK_VERIFY_SYSTEMOS_IMAGE_BYTES
#define GTA4L_EMMC_BLOCK_VERIFY_SYSTEMOS_IMAGE_BYTES 3303014400ull
#endif
#define GTA4L_VERIFY_IMAGE_BYTES(index) \
	(((index) == 0u) ? GTA4L_EMMC_BLOCK_VERIFY_OS_IMAGE_BYTES : \
	GTA4L_EMMC_BLOCK_VERIFY_SYSTEMOS_IMAGE_BYTES)
#define GTA4L_VERIFY_TABLE_BYTES(index) \
	(((index) == 0u) ? GTA4L_EMMC_BLOCK_VERIFY_OS_TABLE_BYTES : \
	GTA4L_EMMC_BLOCK_VERIFY_SYSTEMOS_TABLE_BYTES)
#endif

#include "Gta4lEmmc.h"
#include "Gta4lEmmcPlatform.h"
#include "Gta4lEmmcBlock.h"
#include "Gta4lEmmcBlockCore.h"
#include "Gta4lEmmcBlockSha.h"

/* S5z37: verified-read run cache geometry. One run is the nine-span verify
 * buffer (36 KiB on the board). Four direct-mapped slots cover the concurrent
 * readers; the history ring keeps random access from paying for readahead. */
#define GTA4L_EMMC_BLOCK_RUN_SLOTS 4u
#define GTA4L_EMMC_BLOCK_RUN_HISTORY 16u
#define GTA4L_EMMC_BLOCK_RUN_BYTES \
	(GTA4L_EMMC_BLOCK_VERIFY_MAX_SPANS * \
	GTA4L_EMMC_BLOCK_VERIFY_BLOCK_BYTES)

/* S5i: successful verified 4 KiB spans and their bytes. */
volatile uint64_t gta4l_emmc_verify_spans = 0;
volatile uint64_t gta4l_emmc_verify_bytes = 0;

/* S5z36: where the verified-read phase spends its time. One counter per
 * phase, in 19.2 MHz CNTVCT ticks: the verifyLock wait, the transport read,
 * the per-span SHA-384 verification and the copy into the caller's buffer.
 * The three phases dominate verifiedWindowRead, so their sum is the phase
 * total; calls counts the parent requests that entered it. */
volatile uint64_t gta4l_emmc_verify_calls = 0;
volatile uint64_t gta4l_emmc_verify_lock_ticks = 0;
volatile uint64_t gta4l_emmc_verify_io_ticks = 0;
volatile uint64_t gta4l_emmc_verify_hash_ticks = 0;
volatile uint64_t gta4l_emmc_verify_copy_ticks = 0;

/* Host tests run on a machine without CNTVCT; there the counters stay 0 and
 * the adapters still compile unchanged. */
static inline uint64_t
gta4l_verify_ticks(void)
{
#ifdef GTA4L_EMMC_BLOCK_HOST_TEST
	return 0;
#else
	uint64_t value;
	__asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(value));
	return value;
#endif
}

/* S5j: parent (caller) read requests per window. Counts are cumulative and
 * approximate under concurrency; they store no content. */
struct gta4l_window_activity {
	volatile uint64_t reads, blocks, bytes, errors, verify;
	volatile uint64_t first, last, min, max;
	volatile uint64_t bin4k, bin64k, binbig;
	volatile uint64_t pid1, pid0, pidother;
};
struct gta4l_window_activity gta4l_window_activity[2];

/* Phase 0 timing counters. The store path is synchronous, so these are
 * accumulated without a lock; the sampling thread only reads them. */
static volatile uint64_t g_stats_sr_calls, g_stats_sr_blocks;
static volatile uint64_t g_stats_sw_calls, g_stats_sw_blocks;
static volatile uint64_t g_stats_gate_wait_us, g_stats_gate_hold_us;
static volatile uint64_t g_stats_gate_hold_max_us;
static volatile uint64_t g_stats_c24_count, g_stats_c24_us, g_stats_c24_max_us;
static volatile uint64_t g_stats_adma_writes, g_stats_adma_write_fails;
static volatile uint64_t g_stats_record_writes;
static volatile uint64_t g_stats_open_us;
/* Set immediately before a diagnostic panic. The panic screen parks only the
 * calling CPU, so the other cores keep running; from the latch on, every store
 * write fails closed and nothing changes the Data store after the snapshot. */
static volatile uint32_t g_store_panic_latched;
/* 1 when the freeze drained the controller gate, 0 on its bounded timeout. */
static volatile uint32_t g_store_freeze_drained;
static volatile uint32_t g_store_device_type, g_store_wr_rel_param;
static volatile uint32_t g_store_hs_timing;
static volatile uint32_t g_store_bus_width;
static volatile uint32_t g_store_ddr;
static volatile uint32_t g_store_ddr_test;
static volatile uint64_t g_store_clock_hz;
static volatile uint32_t g_store_wr_rel_set, g_store_rel_wr_sec_c;
/* The store handshake crosses threads: RamBlock asks for the persistent
 * mode before the eMMC driver finishes publishing the verified windows.
 * These stamps show whether the open had to wait for the owner. */
static volatile uint32_t g_store_mode_reported;
static volatile uint64_t g_store_owner_us, g_store_open_call_us;
static volatile uint64_t g_store_open_wait_us;
static uint32_t g_stats_deadline_s, g_stats_interval_s;
static uint32_t g_stats_q1 __attribute__((unused));
static uint32_t g_stats_started __attribute__((unused));
static uint32_t g_stats_armed __attribute__((unused));
/* Temporary boot trace (gta4l-emmc-trace=SECONDS, first 300 s) so the quiet
 * launchd window can be attributed to root reads or Data store writes. */
static uint32_t g_emmc_trace_interval_s __attribute__((unused));

extern "C" {
#if defined(XNU_NATIVE_RAM_BLOCK) && XNU_NATIVE_RAM_BLOCK
/* RamBlock's persist overlay reads this diagnostic cut mode. Weak so the 17
 * series' canary global stays the strong definition; the 18 series has none. */
__attribute__((weak)) volatile uint32_t gta4l_store_cut_mode;
#endif
extern volatile uint64_t native_ram_block_reads;
extern volatile uint64_t native_ram_block_writes;
extern volatile uint64_t native_ram_block_read_bytes;
extern volatile uint64_t native_ram_block_write_bytes;
extern volatile uint64_t native_ram_block_lock_wait_ns;
extern volatile uint64_t native_ram_block_lock_hold_ns;
extern volatile uint64_t native_ram_block_lock_hold_max_ns;
extern volatile uint64_t native_ram_block_read_lock_wait_ns;
extern volatile uint64_t native_ram_block_write_lock_wait_ns;
extern volatile uint64_t native_ram_block_read_lock_max_ns;
extern volatile uint64_t native_ram_block_write_lock_max_ns;
extern volatile uint64_t native_ram_block_read_waits;
extern volatile uint64_t native_ram_block_write_waits;
extern volatile uint64_t native_ram_block_read_wait_1ms;
extern volatile uint64_t native_ram_block_read_wait_10ms;
extern volatile uint64_t native_ram_block_read_wait_100ms;
extern volatile uint64_t native_ram_block_read_lock_hold_max_ns;
extern volatile uint64_t native_ram_block_write_lock_hold_max_ns;
extern volatile uint64_t native_ram_block_gate_handoffs;
extern volatile uint64_t native_ram_block_read_wait_handoffs_max;
extern volatile uint64_t native_ram_block_write_hold_100ms;
extern volatile uint64_t native_ram_block_reader_streak_hits;
extern volatile uint64_t native_ram_block_gate_lost_wakeups;
extern volatile uint32_t native_ram_block_reader_queue_max;
extern volatile uint32_t native_ram_block_writer_queue_max;
extern volatile uint32_t native_data_persist_state;
#ifdef GTA4L_EMMC_BLOCK_HOST_TEST
/* The host harness does not link RamBlock; the counters stay zero. */
volatile uint64_t native_ram_block_reads;
volatile uint64_t native_ram_block_writes;
volatile uint64_t native_ram_block_read_bytes;
volatile uint64_t native_ram_block_write_bytes;
volatile uint64_t native_ram_block_lock_wait_ns;
volatile uint64_t native_ram_block_lock_hold_ns;
volatile uint64_t native_ram_block_lock_hold_max_ns;
volatile uint64_t native_ram_block_read_lock_wait_ns;
volatile uint64_t native_ram_block_write_lock_wait_ns;
volatile uint64_t native_ram_block_read_lock_max_ns;
volatile uint64_t native_ram_block_write_lock_max_ns;
volatile uint64_t native_ram_block_read_waits;
volatile uint64_t native_ram_block_write_waits;
volatile uint64_t native_ram_block_read_wait_1ms;
volatile uint64_t native_ram_block_read_wait_10ms;
volatile uint64_t native_ram_block_read_wait_100ms;
volatile uint64_t native_ram_block_read_lock_hold_max_ns;
volatile uint64_t native_ram_block_write_lock_hold_max_ns;
volatile uint64_t native_ram_block_gate_handoffs;
volatile uint64_t native_ram_block_read_wait_handoffs_max;
volatile uint64_t native_ram_block_write_hold_100ms;
volatile uint64_t native_ram_block_reader_streak_hits;
volatile uint64_t native_ram_block_gate_lost_wakeups;
volatile uint32_t native_ram_block_reader_queue_max;
volatile uint32_t native_ram_block_writer_queue_max;
volatile uint32_t native_data_persist_state;
#endif
}

static uint64_t
gta4l_stats_now_us(void)
{
	uint64_t hz = gta4l_emmc_platform_counter_hz();
	uint64_t now = gta4l_emmc_platform_counter();

	return (hz != 0u) ? ((now * 1000000ull) / hz) : 0ull;
}

static void
gta4l_stats_add(volatile uint64_t *value, uint64_t amount)
{
	__atomic_fetch_add(value, amount, __ATOMIC_RELAXED);
}

static void
gta4l_stats_max(volatile uint64_t *value, uint64_t amount)
{
	uint64_t prior = __atomic_load_n(value, __ATOMIC_RELAXED);

	while ((amount > prior) &&
	    !__atomic_compare_exchange_n(value, &prior, amount, 0,
	    __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
	}
}

/* Close one controller-gate hold that started at t1 (microseconds). */
static void __attribute__((unused))
gta4l_stats_hold(uint64_t t1)
{
	uint64_t hold = gta4l_stats_now_us() - t1;

	gta4l_stats_add(&g_stats_gate_hold_us, hold);
	gta4l_stats_max(&g_stats_gate_hold_max_us, hold);
}

struct gta4l_stats_line {
	uint64_t t;
	uint64_t ram_r, ram_w, ram_rb, ram_wb;
	uint64_t sr_calls, sr_blocks, sw_calls, sw_blocks;
	uint64_t c24, c24_us, c24_max;
	uint64_t gate_wait, gate_hold, gate_max;
	uint64_t lock_wait, lock_hold, lock_max;
	uint64_t r_lock_wait, w_lock_wait, r_lock_max, w_lock_max;
	uint64_t r_waits, w_waits;
	uint64_t r_wait_1ms, r_wait_10ms, r_wait_100ms;
	uint64_t r_hold_max, w_hold_max, r_wait_handoffs;
	uint64_t w_hold_100ms, reader_streak_hits, gate_lost_wakeups;
	uint64_t reader_queue_max, writer_queue_max;
	uint64_t open_us;
};

#define GTA4L_STATS_RING 16
static struct gta4l_stats_line g_stats_ring[GTA4L_STATS_RING];
static uint32_t g_stats_count;
static char g_stats_text[4096];

static void
gta4l_stats_sample(uint32_t seconds)
{
	struct gta4l_stats_line *line;

	if (g_stats_count >= GTA4L_STATS_RING) {
		return;
	}
	line = &g_stats_ring[g_stats_count++];
	line->t = seconds;
	line->ram_r = __atomic_load_n(&native_ram_block_reads, __ATOMIC_RELAXED);
	line->ram_w = __atomic_load_n(&native_ram_block_writes, __ATOMIC_RELAXED);
	line->ram_rb = __atomic_load_n(&native_ram_block_read_bytes,
	    __ATOMIC_RELAXED);
	line->ram_wb = __atomic_load_n(&native_ram_block_write_bytes,
	    __ATOMIC_RELAXED);
	line->sr_calls = __atomic_load_n(&g_stats_sr_calls, __ATOMIC_RELAXED);
	line->sr_blocks = __atomic_load_n(&g_stats_sr_blocks, __ATOMIC_RELAXED);
	line->sw_calls = __atomic_load_n(&g_stats_sw_calls, __ATOMIC_RELAXED);
	line->sw_blocks = __atomic_load_n(&g_stats_sw_blocks, __ATOMIC_RELAXED);
	line->c24 = __atomic_load_n(&g_stats_c24_count, __ATOMIC_RELAXED);
	line->c24_us = __atomic_load_n(&g_stats_c24_us, __ATOMIC_RELAXED);
	line->c24_max = __atomic_load_n(&g_stats_c24_max_us, __ATOMIC_RELAXED);
	line->gate_wait = __atomic_load_n(&g_stats_gate_wait_us, __ATOMIC_RELAXED);
	line->gate_hold = __atomic_load_n(&g_stats_gate_hold_us, __ATOMIC_RELAXED);
	line->gate_max = __atomic_load_n(&g_stats_gate_hold_max_us,
	    __ATOMIC_RELAXED);
	line->lock_wait = __atomic_load_n(&native_ram_block_lock_wait_ns,
	    __ATOMIC_RELAXED) / 1000u;
	line->lock_hold = __atomic_load_n(&native_ram_block_lock_hold_ns,
	    __ATOMIC_RELAXED) / 1000u;
	line->lock_max = __atomic_load_n(&native_ram_block_lock_hold_max_ns,
	    __ATOMIC_RELAXED) / 1000u;
	line->r_lock_wait = __atomic_load_n(
	    &native_ram_block_read_lock_wait_ns, __ATOMIC_RELAXED) / 1000u;
	line->w_lock_wait = __atomic_load_n(
	    &native_ram_block_write_lock_wait_ns, __ATOMIC_RELAXED) / 1000u;
	line->r_lock_max = __atomic_load_n(
	    &native_ram_block_read_lock_max_ns, __ATOMIC_RELAXED) / 1000u;
	line->w_lock_max = __atomic_load_n(
	    &native_ram_block_write_lock_max_ns, __ATOMIC_RELAXED) / 1000u;
	line->r_waits = __atomic_load_n(&native_ram_block_read_waits,
	    __ATOMIC_RELAXED);
	line->w_waits = __atomic_load_n(&native_ram_block_write_waits,
	    __ATOMIC_RELAXED);
	line->r_wait_1ms = __atomic_load_n(&native_ram_block_read_wait_1ms,
	    __ATOMIC_RELAXED);
	line->r_wait_10ms = __atomic_load_n(&native_ram_block_read_wait_10ms,
	    __ATOMIC_RELAXED);
	line->r_wait_100ms = __atomic_load_n(&native_ram_block_read_wait_100ms,
	    __ATOMIC_RELAXED);
	line->r_hold_max = __atomic_load_n(
	    &native_ram_block_read_lock_hold_max_ns,
	    __ATOMIC_RELAXED) / 1000u;
	line->w_hold_max = __atomic_load_n(
	    &native_ram_block_write_lock_hold_max_ns,
	    __ATOMIC_RELAXED) / 1000u;
	line->r_wait_handoffs = __atomic_load_n(
	    &native_ram_block_read_wait_handoffs_max, __ATOMIC_RELAXED);
	line->w_hold_100ms = __atomic_load_n(
	    &native_ram_block_write_hold_100ms, __ATOMIC_RELAXED);
	line->reader_streak_hits = __atomic_load_n(
	    &native_ram_block_reader_streak_hits, __ATOMIC_RELAXED);
	line->gate_lost_wakeups = __atomic_load_n(
	    &native_ram_block_gate_lost_wakeups, __ATOMIC_RELAXED);
	line->reader_queue_max = __atomic_load_n(
	    &native_ram_block_reader_queue_max, __ATOMIC_RELAXED);
	line->writer_queue_max = __atomic_load_n(
	    &native_ram_block_writer_queue_max, __ATOMIC_RELAXED);
	line->open_us = __atomic_load_n(&g_stats_open_us, __ATOMIC_RELAXED);
}

static void __attribute__((unused))
gta4l_emmc_trace_print(void)
{
	const struct gta4l_window_activity *os = &gta4l_window_activity[0];
	const struct gta4l_window_activity *sys = &gta4l_window_activity[1];

	IOLog("GTA4L-EMMC TRACE: rr=%llu rw=%llu rb=%llu wb=%llu "
	    "sr=%llu sb=%llu sw=%llu swb=%llu c24=%llu cmx=%llu "
	    "gw=%llu gh=%llu gmx=%llu lw=%llu lh=%llu lmx=%llu "
	    "o_r=%llu o_b=%llu o_v=%llu s_r=%llu s_b=%llu s_v=%llu\n",
	    (unsigned long long)__atomic_load_n(&native_ram_block_reads,
	    __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&native_ram_block_writes,
	    __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&native_ram_block_read_bytes,
	    __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&native_ram_block_write_bytes,
	    __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&g_stats_sr_calls,
	    __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&g_stats_sr_blocks,
	    __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&g_stats_sw_calls,
	    __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&g_stats_sw_blocks,
	    __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&g_stats_c24_count,
	    __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&g_stats_c24_max_us,
	    __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&g_stats_gate_wait_us,
	    __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&g_stats_gate_hold_us,
	    __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&g_stats_gate_hold_max_us,
	    __ATOMIC_RELAXED),
	    (unsigned long long)(__atomic_load_n(&native_ram_block_lock_wait_ns,
	    __ATOMIC_RELAXED) / 1000u),
	    (unsigned long long)(__atomic_load_n(&native_ram_block_lock_hold_ns,
	    __ATOMIC_RELAXED) / 1000u),
	    (unsigned long long)(__atomic_load_n(&native_ram_block_lock_hold_max_ns,
	    __ATOMIC_RELAXED) / 1000u),
	    (unsigned long long)__atomic_load_n(&os->reads, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&os->blocks, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&os->verify, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&sys->reads, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&sys->blocks, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&sys->verify, __ATOMIC_RELAXED));
}

static void gta4l_stats_freeze(void);

/* Runs on the report thread after the windows are published, so the panic
 * path is the one already proven by the scratch and deadline images. */
static void __attribute__((unused))
gta4l_stats_run(void)
{
	uint32_t elapsed = 0u;

	while ((elapsed + g_stats_interval_s) < g_stats_deadline_s) {
		IOSleep(g_stats_interval_s * 1000u);
		elapsed += g_stats_interval_s;
		gta4l_stats_sample(elapsed);
	}
	if (elapsed < g_stats_deadline_s) {
		IOSleep((g_stats_deadline_s - elapsed) * 1000u);
		gta4l_stats_freeze();
		gta4l_stats_sample(g_stats_deadline_s);
	} else {
		gta4l_stats_freeze();
	}
	{
		uint32_t i;
		size_t used = 0u;
		uint64_t hz = gta4l_emmc_platform_counter_hz();
		uint64_t verifyCalls = __atomic_load_n(
		    &gta4l_emmc_verify_calls, __ATOMIC_RELAXED);
		uint64_t verifySpans = __atomic_load_n(
		    &gta4l_emmc_verify_spans, __ATOMIC_RELAXED);
		uint64_t verifyTicks = __atomic_load_n(
		    &gta4l_emmc_verify_io_ticks, __ATOMIC_RELAXED);
		uint64_t verifyMs = (hz != 0u) ?
		    (verifyTicks * 1000u) / hz : 0u;
		uint64_t recordWrites = __atomic_load_n(
		    &g_stats_record_writes, __ATOMIC_RELAXED);
		uint32_t freezeDrained = __atomic_load_n(
		    &g_store_freeze_drained, __ATOMIC_RELAXED);
		uint64_t rHoldMax = 0u, wHoldMax = 0u, rWaitHandoffs = 0u;
		uint64_t wHold100 = 0u, rsc = 0u, glw = 0u;
		uint64_t qrm = 0u, qwm = 0u;

		if (g_stats_count != 0u) {
			const struct gta4l_stats_line *last =
			    &g_stats_ring[g_stats_count - 1u];

			rHoldMax = last->r_hold_max;
			wHoldMax = last->w_hold_max;
			rWaitHandoffs = last->r_wait_handoffs;
			wHold100 = last->w_hold_100ms;
			rsc = last->reader_streak_hits;
			glw = last->gate_lost_wakeups;
			qrm = last->reader_queue_max;
			qwm = last->writer_queue_max;
		}

		used += (size_t)snprintf(g_stats_text + used,
		    sizeof(g_stats_text) - used,
		    "GTA4L-EMMC-STATS n=%u interval=%us dt=%u wrp=%u wrs=%u "
		    "rws=%u hs=%u bw=%u ddr=%u ddrt=%u clk=%llu vr=%llu "
		    "vs=%llu vi=%llu pm=%u ps=%u ow=%llu at=%llu aw=%llu "
		    "dw=%llu dx=%llu rk=%llu lk=%u q1=%u "
		    "rmx=%llu wmx=%llu rhm=%llu wh100=%llu rsc=%llu glw=%llu "
		    "qrm=%llu qwm=%llu\n",
		    g_stats_count, g_stats_interval_s, g_store_device_type,
		    g_store_wr_rel_param, g_store_wr_rel_set,
		    g_store_rel_wr_sec_c, g_store_hs_timing,
		    g_store_bus_width, g_store_ddr, g_store_ddr_test,
		    (unsigned long long)g_store_clock_hz,
		    (unsigned long long)verifyCalls,
		    (unsigned long long)verifySpans,
		    (unsigned long long)verifyMs,
		    g_store_mode_reported,
		    __atomic_load_n(&native_data_persist_state, __ATOMIC_RELAXED),
		    (unsigned long long)(__atomic_load_n(&g_store_owner_us,
		    __ATOMIC_RELAXED) / 1000u),
		    (unsigned long long)(__atomic_load_n(&g_store_open_call_us,
		    __ATOMIC_RELAXED) / 1000u),
		    (unsigned long long)(__atomic_load_n(&g_store_open_wait_us,
		    __ATOMIC_RELAXED) / 1000u),
		    (unsigned long long)__atomic_load_n(&g_stats_adma_writes,
		    __ATOMIC_RELAXED),
		    (unsigned long long)__atomic_load_n(
		    &g_stats_adma_write_fails, __ATOMIC_RELAXED),
		    (unsigned long long)recordWrites, freezeDrained,
		    g_stats_q1, (unsigned long long)rHoldMax,
		    (unsigned long long)wHoldMax,
		    (unsigned long long)rWaitHandoffs,
		    (unsigned long long)wHold100,
		    (unsigned long long)rsc,
		    (unsigned long long)glw,
		    (unsigned long long)qrm,
		    (unsigned long long)qwm);
		for (i = 0u; (i < g_stats_count) && (used < sizeof(g_stats_text));
		    i++) {
			const struct gta4l_stats_line *l = &g_stats_ring[i];

			if (g_stats_q1 != 0u) {
				used += (size_t)snprintf(g_stats_text + used,
				    sizeof(g_stats_text) - used,
				    "t=%llu wbk=%llu lwr=%llu lww=%llu "
				    "lmr=%llu lmw=%llu nr=%llu nw=%llu "
				    "h1=%llu h10=%llu h100=%llu\n",
				    (unsigned long long)l->t,
				    (unsigned long long)l->sw_blocks,
				    (unsigned long long)l->r_lock_wait,
				    (unsigned long long)l->w_lock_wait,
				    (unsigned long long)l->r_lock_max,
				    (unsigned long long)l->w_lock_max,
				    (unsigned long long)l->r_waits,
				    (unsigned long long)l->w_waits,
				    (unsigned long long)l->r_wait_1ms,
				    (unsigned long long)l->r_wait_10ms,
				    (unsigned long long)l->r_wait_100ms);
				continue;
			}
			used += (size_t)snprintf(g_stats_text + used,
			    sizeof(g_stats_text) - used,
			    "t=%llu rr=%llu rw=%llu rb=%llu wb=%llu "
			    "sr=%llu sb=%llu sw=%llu wbk=%llu "
			    "cw=%llu cus=%llu cmx=%llu "
			    "gw=%llu gh=%llu gmx=%llu "
			    "lw=%llu lh=%llu lmx=%llu op=%llu\n",
			    (unsigned long long)l->t,
			    (unsigned long long)l->ram_r,
			    (unsigned long long)l->ram_w,
			    (unsigned long long)l->ram_rb,
			    (unsigned long long)l->ram_wb,
			    (unsigned long long)l->sr_calls,
			    (unsigned long long)l->sr_blocks,
			    (unsigned long long)l->sw_calls,
			    (unsigned long long)l->sw_blocks,
			    (unsigned long long)l->c24,
			    (unsigned long long)l->c24_us,
			    (unsigned long long)l->c24_max,
			    (unsigned long long)l->gate_wait,
			    (unsigned long long)l->gate_hold,
			    (unsigned long long)l->gate_max,
			    (unsigned long long)l->lock_wait,
			    (unsigned long long)l->lock_hold,
			    (unsigned long long)l->lock_max,
			    (unsigned long long)l->open_us);
		}
	}
	__atomic_store_n(&g_store_panic_latched, 1u, __ATOMIC_RELEASE);
	panic("%s", g_stats_text);
}


static void
gta4l_window_parent(const char *label, uint64_t lba, uint32_t nblks,
    int verify, int error)
{
	unsigned index = (label != NULL && label[0] == 'S') ? 1u : 0u;
	struct gta4l_window_activity *s = &gta4l_window_activity[index];
	uint64_t bytes = (uint64_t)nblks * GTA4L_EMMC_BLOCK_BYTES;
	uint64_t prior;
	uint64_t current;
	int pid = 0;

#ifndef GTA4L_EMMC_BLOCK_HOST_TEST
	pid = proc_selfpid();
#endif
	if (verify) {
		__atomic_fetch_add(&s->verify, 1, __ATOMIC_RELAXED);
	} else {
		prior = __atomic_load_n(&s->reads, __ATOMIC_RELAXED);
		if (prior == 0) {
			__atomic_store_n(&s->first, lba, __ATOMIC_RELAXED);
			__atomic_store_n(&s->min, lba, __ATOMIC_RELAXED);
			__atomic_store_n(&s->max, lba + nblks, __ATOMIC_RELAXED);
		} else {
			current = __atomic_load_n(&s->min, __ATOMIC_RELAXED);
			if (lba < current) {
				__atomic_store_n(&s->min, lba, __ATOMIC_RELAXED);
			}
			current = __atomic_load_n(&s->max, __ATOMIC_RELAXED);
			if (lba + nblks > current) {
				__atomic_store_n(&s->max, lba + nblks,
				    __ATOMIC_RELAXED);
			}
		}
		__atomic_store_n(&s->last, lba, __ATOMIC_RELAXED);
		__atomic_fetch_add(&s->reads, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&s->blocks, nblks, __ATOMIC_RELAXED);
		__atomic_fetch_add(&s->bytes, bytes, __ATOMIC_RELAXED);
		if (bytes <= 4096u) {
			__atomic_fetch_add(&s->bin4k, 1, __ATOMIC_RELAXED);
		} else if (bytes <= 65536u) {
			__atomic_fetch_add(&s->bin64k, 1, __ATOMIC_RELAXED);
		} else {
			__atomic_fetch_add(&s->binbig, 1, __ATOMIC_RELAXED);
		}
		if (pid == 1) {
			__atomic_fetch_add(&s->pid1, 1, __ATOMIC_RELAXED);
		} else if (pid == 0) {
			__atomic_fetch_add(&s->pid0, 1, __ATOMIC_RELAXED);
		} else {
			__atomic_fetch_add(&s->pidother, 1, __ATOMIC_RELAXED);
		}
	}
	if (error) {
		__atomic_fetch_add(&s->errors, 1, __ATOMIC_RELAXED);
	}
}

extern "C" void
native_gta4l_emmc_window(unsigned index, uint64_t out[15])
{
	struct gta4l_window_activity *s;

	if (out == nullptr) {
		return;
	}
	if (index > 1u) {
		index = 1u;
	}
	s = &gta4l_window_activity[index];
	out[0] = s->reads;
	out[1] = s->blocks;
	out[2] = s->errors;
	out[3] = s->first;
	out[4] = s->last;
	out[5] = s->min;
	out[6] = s->max;
	out[7] = s->bin4k;
	out[8] = s->bin64k;
	out[9] = s->binbig;
	out[10] = s->pid1;
	out[11] = s->pid0;
	out[12] = s->pidother;
	out[13] = s->verify;
	out[14] = s->bytes;
}

extern "C" void
native_gta4l_emmc_activity(uint64_t *requests, uint64_t *blocks)
{
	if (requests != nullptr) {
		*requests = gta4l_emmc_lifetime_read_requests;
	}
	if (blocks != nullptr) {
		*blocks = gta4l_emmc_lifetime_read_blocks;
	}
}

/* S5i: verify spans versus all core reads, plus the repeated-LBA sketch.
 * Lock-free reads; the sketch is approximate under concurrency. */
/* S5z36: verified-read phase times in CNTVCT ticks. */
extern "C" void
native_gta4l_emmc_verify_times(uint64_t out[5])
{
	if (out == nullptr) {
		return;
	}
	out[0] = gta4l_emmc_verify_calls;
	out[1] = gta4l_emmc_verify_lock_ticks;
	out[2] = gta4l_emmc_verify_io_ticks;
	out[3] = gta4l_emmc_verify_hash_ticks;
	out[4] = gta4l_emmc_verify_copy_ticks;
}

extern "C" void
native_gta4l_emmc_activity2(uint64_t *verify_spans, uint64_t *verify_bytes,
    uint64_t *repeat, uint64_t *last_lba, uint64_t *hot_lba,
    uint64_t *hot_count)
{
	uint64_t best = 0, best_lba = 0;
	uint32_t index;

	for (index = 0; index < GTA4L_EMMC_SKETCH_SLOTS; index++) {
		uint64_t lba = __atomic_load_n(&gta4l_emmc_sketch[index].lba,
		    __ATOMIC_RELAXED);
		uint32_t count = __atomic_load_n(
		    &gta4l_emmc_sketch[index].count, __ATOMIC_RELAXED);

		if (count > best) {
			best = count;
			best_lba = lba;
		}
	}
	if (verify_spans != nullptr) {
		*verify_spans = gta4l_emmc_verify_spans;
	}
	if (verify_bytes != nullptr) {
		*verify_bytes = gta4l_emmc_verify_bytes;
	}
	if (repeat != nullptr) {
		*repeat = gta4l_emmc_sketch_repeat;
	}
	if (last_lba != nullptr) {
		*last_lba = gta4l_emmc_sketch_last_lba;
	}
	if (hot_lba != nullptr) {
		*hot_lba = best_lba;
	}
	if (hot_count != nullptr) {
		*hot_count = best;
	}
}

#if GTA4L_EMMC_BLOCK_VERIFY_BUILT
struct gta4l_verified_window_state;
static struct gta4l_verified_window_state *gta4l_verified_by_label(
    const char *label);
#endif

#ifndef GTA4L_EMMC_BLOCK_HOST_TEST
extern "C" kern_return_t kernel_thread_start(void (*)(void *, wait_result_t),
    void *, thread_t *);
extern "C" void thread_deallocate(thread_t);
extern "C" thread_t current_thread(void);
extern "C" kern_return_t thread_terminate(thread_t);
#endif

#define GTA4L_EMMC_BLOCK_CONTENT_BYTES 48u
#define GTA4L_EMMC_BLOCK_ANCESTRY_DEPTH 4u
#define GTA4L_EMMC_BLOCK_CLOCK_HZ 400000u
#define GTA4L_EMMC_BLOCK_WATCHDOG_MS 30000u

static_assert(GTA4L_EMMC_BLOCK_SPEED_BUDGET_MS +
    GTA4L_EMMC_BLOCK_SPEED_RECOVER_MS <= 38230u,
    "S1 worst pre-watchdog path must stay inside the N10.24 envelope");
static_assert(GTA4L_EMMC_BLOCK_SPEED_WINDOW_BYTES == 4096u,
    "S1 speed window must be the 4 KiB pass");
static_assert(GTA4L_EMMC_BLOCK_SPEED_CASE_BLOCKS ==
    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BLOCKS,
    "S1 case blocks must match the shared two-block case");
static_assert(GTA4L_EMMC_BLOCK_SPEED_CASE_BYTES ==
    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BYTES,
    "S1 case bytes must match the shared two-block case");
static_assert(GTA4L_EMMC_BLOCK_SPEED_WINDOW_BYTES ==
    GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BYTES,
    "S1 window must cover the shared eight-block reference");
static_assert(GTA4L_EMMC_BLOCK_SPEED_CASE_WORST_MS ==
    (GTA4L_EMMC_CMD_TIMEOUT_US + GTA4L_EMMC_DATA_TIMEOUT_US +
    GTA4L_EMMC_DATA_DRAIN_US + GTA4L_EMMC_CMD_TIMEOUT_US +
    GTA4L_EMMC_CMD_TIMEOUT_US) / 1000u,
    "S1 in-flight case bound must match the transport timeouts");
static_assert(GTA4L_EMMC_BLOCK_SPEED_REPORT_WORST_MS +
    GTA4L_EMMC_BLOCK_SPEED_REPORT_MARGIN_MS <=
    GTA4L_EMMC_BLOCK_WATCHDOG_MS,
    "S1 report thread must finish inside the watchdog with its margin");
static_assert(GTA4L_EMMC_BLOCK_SPEED_REPORT_WORST_BYTES <=
    GTA4L_EMMC_BLOCK_REPORT_BYTES,
    "S1 report worst case must fit the report buffer");
static_assert(GTA4L_EMMC_BLOCK_SPEED_REPORT_WORST_BYTES +
    GTA4L_EMMC_BLOCK_SPEEDIO_LINE_BYTES + 1u <=
    GTA4L_EMMC_BLOCK_REPORT_BYTES,
    "S1 report with SPEEDIO must fit the report buffer");
static_assert(GTA4L_EMMC_BLOCK_BULK_STREAM_BUDGET_MS <
    GTA4L_EMMC_BLOCK_BULK_TOTAL_BUDGET_MS,
    "S2 bulk stream loop must fit the inclusive transport budget");
static_assert(GTA4L_EMMC_BLOCK_BULK_CMD12_TAIL_MS ==
    (GTA4L_EMMC_CMD_TIMEOUT_US + GTA4L_EMMC_CMD_TIMEOUT_US) / 1000u,
    "S2 stop tail must match the two CMD12 command bounds");
static_assert(GTA4L_EMMC_BLOCK_BULK_REPORT_WORST_MS +
    GTA4L_EMMC_BLOCK_BULK_REPORT_MARGIN_MS <=
    GTA4L_EMMC_BLOCK_WATCHDOG_MS,
    "S2 bulk report thread must finish inside the watchdog with its margin");
static_assert(GTA4L_EMMC_BLOCK_BULK_REGION_BYTES ==
    GTA4L_EMMC_BLOCK_BULK_CHUNKS * GTA4L_EMMC_BLOCK_BULK_CHUNK_BYTES,
    "S2 bulk chunks must cover the whole BOOT region");
static_assert(GTA4L_EMMC_BLOCK_BULK_WINDOWS ==
    GTA4L_EMMC_BLOCK_BULK_ALIGNED_WINDOWS +
    GTA4L_EMMC_BLOCK_BULK_UNALIGNED_WINDOWS,
    "S2 bulk windows must cover the aligned and unaligned sets");
static_assert(GTA4L_EMMC_BLOCK_BULK_REPORT_WORST_BYTES <=
    GTA4L_EMMC_BLOCK_REPORT_BYTES,
    "S2 bulk report worst case must fit the report buffer");
static_assert(GTA4L_EMMC_BLOCK_LIVE_REPORT_WORST_MS +
    GTA4L_EMMC_BLOCK_LIVE_REPORT_MARGIN_MS <=
    GTA4L_EMMC_BLOCK_WATCHDOG_MS,
    "S3 live report thread must finish inside the watchdog with its margin");
static_assert(GTA4L_EMMC_BLOCK_LIVE_REREAD_MS ==
    GTA4L_EMMC_BLOCK_BULK_TOTAL_BUDGET_MS,
    "S3 live re-read must reuse the bulk total budget");
static_assert(GTA4L_EMMC_BLOCK_WINDOWS_READ_BUDGET_MS +
    GTA4L_EMMC_BLOCK_WINDOWS_REPORT_MARGIN_MS <=
    GTA4L_EMMC_BLOCK_WATCHDOG_MS,
    "S4 windows read budget must stay under the watchdog");
static_assert(GTA4L_EMMC_BLOCK_WINDOWS_MEDIA_POLL_MS != 0u,
    "S4 window media poll must be nonzero");
static_assert((GTA4L_EMMC_BLOCK_WINDOWS_MEDIA_WAIT_MS %
    GTA4L_EMMC_BLOCK_WINDOWS_MEDIA_POLL_MS) == 0u,
    "S4 window media wait must be a whole number of polls");
static_assert(GTA4L_EMMC_BLOCK_WINDOWS_PART_STEP_MS != 0u,
    "S4 userdata discovery poll must be nonzero");
static_assert((GTA4L_EMMC_BLOCK_WINDOWS_WHOLE_WAIT_MS %
    GTA4L_EMMC_BLOCK_WINDOWS_PART_STEP_MS) == 0u,
    "S4 whole media wait must be a whole number of polls");
static_assert((GTA4L_EMMC_BLOCK_WINDOWS_PART_WAIT_MS %
    GTA4L_EMMC_BLOCK_WINDOWS_PART_STEP_MS) == 0u,
    "S4 userdata wait must be a whole number of polls");
static_assert(GTA4L_EMMC_BLOCK_WINDOWS_WHOLE_WAIT_MS +
    GTA4L_EMMC_BLOCK_WINDOWS_PART_WAIT_MS +
    GTA4L_EMMC_BLOCK_WINDOWS_MEDIA_WAIT_MS *
    GTA4L_EMMC_BLOCK_WINDOWS_MAX +
    GTA4L_EMMC_BLOCK_WINDOWS_READ_BUDGET_MS +
    GTA4L_EMMC_BLOCK_WINDOWS_REPORT_MARGIN_MS <=
    GTA4L_EMMC_BLOCK_WATCHDOG_MS,
    "S4 publication waits and reads must stay under the watchdog");

static_assert(GTA4L_EMMC_BLOCK_WIDTHHOLD_WORST_MS <
    GTA4L_EMMC_BLOCK_WATCHDOG_MS,
    "WIDTHHOLD/WIDTHPUB report worst case must stay below the watchdog");

static_assert(GTA4L_EMMC_BLOCK_PARTMAP_WORST_MS <
    GTA4L_EMMC_BLOCK_WATCHDOG_MS,
    "PARTMAP worst case must stay below the watchdog");
static_assert(GTA4L_EMMC_BLOCK_CHUNK_BLOCKS >=
    GTA4L_EMMC_BLOCK_MAX_BLOCKS,
    "one advertised request must fit one core chunk");
static_assert(GTA4L_EMMC_BLOCK_QUAL_THREE_BLOCKS <=
    GTA4L_EMMC_BLOCK_CHUNK_BLOCKS,
    "QUAL cases must fit one core chunk");
static_assert(GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BLOCKS <=
    GTA4L_EMMC_BLOCK_CHUNK_BLOCKS,
    "WIDTHHOLD reference must fit one core chunk");
static_assert(GTA4L_EMMC_BLOCK_PARTMAP_CHUNK_BLOCKS <=
    GTA4L_EMMC_BLOCK_MAX_BLOCKS,
    "PARTMAP chunk must fit the advertised request limit");
static_assert(GTA4L_EMMC_BLOCK_PARTMAP_DMA_BYTES >=
    GTA4L_EMMC_BLOCK_BYTES,
    "PARTMAP bounce must hold at least one block");
static_assert(GTA4L_EMMC_BLOCK_PARTMAP_DMA_BYTES <=
    GTA4L_EMMC_BLOCK_PARTMAP_ARRAY_BYTES,
    "PARTMAP bounce must not exceed the GPT array");
static_assert(GTA4L_EMMC_BLOCK_PARTREAD_WORST_MS <
    GTA4L_EMMC_BLOCK_WATCHDOG_MS,
    "PARTREAD worst case must stay below the watchdog");
static_assert(GTA4L_EMMC_BLOCK_PARTREAD_MAX_BYTES <=
    GTA4L_EMMC_BLOCK_MAX_BYTES,
    "PARTREAD case must stay inside the 64-block request limit");
static_assert(GTA4L_EMMC_BLOCK_DEBLOCK_WORST_MS <
    GTA4L_EMMC_BLOCK_WATCHDOG_MS,
    "DEBLOCK worst case must stay below the watchdog");
static_assert(GTA4L_EMMC_BLOCK_DEBLOCK_SECTOR_BYTES ==
    GTA4L_EMMC_BLOCK_BYTES,
    "DEBLOCK sector must match the media block size");
static_assert(GTA4L_EMMC_BLOCK_DEBLOCK_MAX_BYTES >=
    GTA4L_EMMC_BLOCK_MAX_BYTES,
    "DEBLOCK bounce must cover the 64-block aligned span");
static_assert(GTA4L_EMMC_BLOCK_DEBLOCK_SEGMENTS > 1u,
    "DEBLOCK must advertise the multi-segment path");
static_assert(GTA4L_EMMC_BLOCK_BREAKUP_WORST_MS <
    GTA4L_EMMC_BLOCK_WATCHDOG_MS,
    "BREAKUP worst case must stay below the watchdog");
static_assert(GTA4L_EMMC_BLOCK_BREAKUP_SECTOR_BYTES ==
    GTA4L_EMMC_BLOCK_BYTES,
    "BREAKUP sector must match the media block size");
static_assert(GTA4L_EMMC_BLOCK_BREAKUP_MAX_BLOCKS == 128u,
    "BREAKUP bounce must cover 128 blocks");
static_assert(GTA4L_EMMC_BLOCK_BREAKUP_MAX_BYTES == 65536u,
    "BREAKUP bounce must be 65,536 bytes");
static_assert(GTA4L_EMMC_BLOCK_BREAKUP_READ_BLOCKS == 8u,
    "BREAKUP must advertise the eight-block read limit");
static_assert(GTA4L_EMMC_BLOCK_BREAKUP_MAX_SUBREQUESTS == 16u,
    "BREAKUP case must not exceed sixteen subrequests");
static_assert(GTA4L_EMMC_BLOCK_BREAKUP_SEGMENTS > 1u,
    "BREAKUP must advertise the multi-segment path");
static_assert(GTA4L_EMMC_BLOCK_BREAKUP_MAX_BYTES >=
    GTA4L_EMMC_BLOCK_DEBLOCK_MAX_BYTES,
    "BREAKUP bounce must cover the largest aligned span");
static_assert(GTA4L_EMMC_BLOCK_SWEEP_WORST_MS <
    GTA4L_EMMC_BLOCK_WATCHDOG_MS,
    "SWEEP worst case must stay below the watchdog");
static_assert(GTA4L_EMMC_BLOCK_SWEEP_SECTOR_BYTES ==
    GTA4L_EMMC_BLOCK_BYTES,
    "SWEEP sector must match the media block size");
static_assert(GTA4L_EMMC_BLOCK_SWEEP_MAX_BLOCKS == 32u,
    "SWEEP must bound a case at 32 blocks");
static_assert(GTA4L_EMMC_BLOCK_SWEEP_MAX_BYTES == 16384u,
    "SWEEP must bound a case at 16,384 bytes");
static_assert(GTA4L_EMMC_BLOCK_SWEEP_READ_BLOCKS == 8u,
    "SWEEP must advertise the eight-block read limit");
static_assert(GTA4L_EMMC_BLOCK_SWEEP_READ_MAX_BYTES == 4096u,
    "SWEEP must advertise the 4,096-byte read limit");
static_assert(GTA4L_EMMC_BLOCK_VERIFY_READ_BYTES ==
    GTA4L_EMMC_BLOCK_MAX_BYTES,
    "one verified 8-page group must equal the 64-block request maximum");
static_assert(GTA4L_EMMC_BLOCK_SWEEP_SEGMENTS == 1u,
    "SWEEP must advertise the single-segment path");
static_assert(GTA4L_EMMC_BLOCK_SWEEP_CASES ==
    (GTA4L_EMMC_BLOCK_SWEEP_ANCHOR_CASES +
    GTA4L_EMMC_BLOCK_SWEEP_RUNTIME_CASES),
    "SWEEP table must hold both anchors and all runtime windows");
static_assert(GTA4L_EMMC_BLOCK_SWEEP_LINE_BYTES <=
    GTA4L_EMMC_BLOCK_REPORT_BYTES,
    "SWEEP summary line must fit the report buffer");
static_assert(GTA4L_EMMC_BLOCK_SWEEPREAD_LINE_BYTES <=
    GTA4L_EMMC_BLOCK_REPORT_BYTES,
    "SWEEP detail line must fit the report buffer");
static_assert(GTA4L_EMMC_BLOCK_CONSUME_WORST_MS <
    GTA4L_EMMC_BLOCK_WATCHDOG_MS,
    "CONSUME conditional worst case must stay below the watchdog");
static_assert(GTA4L_EMMC_BLOCK_CONSUME_SECTOR_BYTES ==
    GTA4L_EMMC_BLOCK_BYTES,
    "CONSUME sector must match the media block size");
static_assert(GTA4L_EMMC_BLOCK_CONSUME_CASE_BLOCKS == 2u,
    "CONSUME window must be two blocks");
static_assert(GTA4L_EMMC_BLOCK_CONSUME_CASE_BYTES == 1024u,
    "CONSUME window must be 1,024 bytes");
static_assert(GTA4L_EMMC_BLOCK_CONSUME_BUFFER_BYTES == 32768u,
    "CONSUME buffer must stay the pinned 32 KiB allocation");
static_assert(GTA4L_EMMC_BLOCK_CONSUME_MAX_BLOCKS ==
    GTA4L_EMMC_BLOCK_MAX_BLOCKS,
    "CONSUME must use the production block advertisement");
static_assert(GTA4L_EMMC_BLOCK_CONSUME_MAX_BYTES ==
    GTA4L_EMMC_BLOCK_MAX_BYTES,
    "CONSUME must use the production byte advertisement");
static_assert(GTA4L_EMMC_BLOCK_CONSUME_SEGMENTS == 1u,
    "CONSUME must use the production single-segment advertisement");
static_assert(GTA4L_EMMC_BLOCK_CONSUME_CASE_TAG != 0u,
    "CONSUME case tag must be nonzero");
static_assert(GTA4L_EMMC_BLOCK_CONSUME_LINE_BYTES <=
    GTA4L_EMMC_BLOCK_REPORT_BYTES,
    "CONSUME summary line must fit the report buffer");
static_assert(GTA4L_EMMC_BLOCK_CONSUMEREAD_LINE_BYTES <=
    GTA4L_EMMC_BLOCK_REPORT_BYTES,
    "CONSUMEREAD detail line must fit the report buffer");
static_assert(GTA4L_EMMC_BLOCK_CONSUMEFAIL_LINE_BYTES <=
    GTA4L_EMMC_BLOCK_REPORT_BYTES,
    "CONSUMEFAIL detail line must fit the report buffer");
static_assert(GTA4L_EMMC_BLOCK_CONSUME_REPORT_WORST_BYTES <=
    GTA4L_EMMC_BLOCK_REPORT_BYTES,
    "CONSUME worst report must fit the report buffer");
static_assert(GTA4L_EMMC_BLOCK_WIDTH_WORST_MS <
    GTA4L_EMMC_BLOCK_WATCHDOG_MS,
    "WIDTH worst case must stay below the watchdog");
static_assert(GTA4L_EMMC_BLOCK_WIDTH_REPORT_MS <
    GTA4L_EMMC_BLOCK_WIDTH_WORST_MS,
    "WIDTH report budget must be inside the worst-case bound");
static_assert(GTA4L_EMMC_BLOCK_WIDTH_REPORT_MS + 13010u ==
    GTA4L_EMMC_BLOCK_WIDTH_WORST_MS,
    "WIDTH report budget plus the pre-watchdog path must equal the bound");
static_assert(GTA4L_EMMC_BLOCK_WIDTHFAIL_LINE_BYTES <
    GTA4L_EMMC_BLOCK_WIDTHREAD_LINE_BYTES,
    "WIDTHFAIL must stay smaller than the WIDTHREAD worst-case line");
static_assert(GTA4L_EMMC_BLOCK_WIDTH_CASE_BYTES <=
    GTA4L_EMMC_BLOCK_MAX_BYTES,
    "WIDTH case must stay inside the 64-block request limit");
static_assert(GTA4L_EMMC_BLOCK_WIDTH_CASE_BLOCKS <=
    GTA4L_EMMC_BLOCK_CHUNK_BLOCKS,
    "WIDTH case must fit one production chunk");
static_assert(GTA4L_EMMC_BLOCK_WIDTH_LINE_BYTES <=
    GTA4L_EMMC_BLOCK_REPORT_BYTES,
    "WIDTH summary line must fit the report buffer");
static_assert(GTA4L_EMMC_BLOCK_WIDTHREAD_LINE_BYTES <=
    GTA4L_EMMC_BLOCK_REPORT_BYTES,
    "WIDTHREAD detail line must fit the report buffer");
static_assert(GTA4L_EMMC_BLOCK_WIDTHFAIL_LINE_BYTES <=
    GTA4L_EMMC_BLOCK_REPORT_BYTES,
    "WIDTHFAIL detail line must fit the report buffer");
static_assert(GTA4L_EMMC_BLOCK_WIDTH_REPORT_WORST_BYTES <=
    GTA4L_EMMC_BLOCK_REPORT_BYTES,
    "WIDTH worst report must fit the report buffer");

/* The exact comparator needs a 16 KiB GPT array plus both validated copies
 * and two media snapshots. Keeping that state in the driver object would
 * exceed the kalloc safe allocation size, so the report thread owns one
 * bounded scratch allocation instead. */
struct gta4l_emmc_block_partmap_scratch {
	uint8_t array[GTA4L_EMMC_BLOCK_PARTMAP_ARRAY_BYTES];
	struct gta4l_emmc_block_gpt gpt;
	struct gta4l_emmc_block_gpt backup;
	struct gta4l_emmc_block_partmap_media
	    media[GTA4L_EMMC_BLOCK_PARTMAP_MAX_MEDIA];
	struct gta4l_emmc_block_partmap_media
	    previous[GTA4L_EMMC_BLOCK_PARTMAP_MAX_MEDIA];
};

struct gta4l_emmc_consume_result {
	uint32_t reason;
	uint32_t attempted;
	int32_t status;
	uint64_t actual;
	uint8_t digest[32];
};

/* The consumer is a distinct IOService identity for IOMedia::open() and
 * IOMedia::read(). It owns the contiguous buffer and the descriptor for the
 * single case; run() frees both on every path. The adapter owns the media
 * references and the report. */
class Gta4lEmmcConsumer : public IOService {
	OSDeclareDefaultStructors(Gta4lEmmcConsumer)

public:
	bool run(IOMedia *boot, uint64_t start, uint32_t length,
	    uint32_t tag, struct gta4l_emmc_consume_result *result);
#ifdef GTA4L_EMMC_BLOCK_HOST_TEST
	void release() override;
#endif
};

OSDefineMetaClassAndStructors(Gta4lEmmcConsumer, IOService)

#ifdef GTA4L_EMMC_BLOCK_HOST_TEST
void
Gta4lEmmcConsumer::release()
{
	gta4l_test.consumer_release_calls++;
}
#endif

bool
Gta4lEmmcConsumer::run(IOMedia *boot, uint64_t start, uint32_t length,
    uint32_t tag, struct gta4l_emmc_consume_result *result)
{
	IOMemoryDescriptor *descriptor;
	IOPhysicalAddress address;
	IOByteCount segmentLength = 0;
	UInt64 actual = 0;
	IOReturn status;
	uint8_t *buffer;

	if ((boot == nullptr) || (result == nullptr)) {
		return false;
	}
	result->reason = GTA4L_EMMC_BLOCK_CONSUME_REASON_NONE;
	result->attempted = 0;
	result->status = 0;
	result->actual = 0;
	bzero(result->digest, sizeof(result->digest));

	buffer = (uint8_t *)IOMallocContiguous(
	    GTA4L_EMMC_BLOCK_CONSUME_BUFFER_BYTES, PAGE_SIZE, nullptr);
	if (buffer == nullptr) {
		result->reason = GTA4L_EMMC_BLOCK_CONSUME_REASON_ALLOC;
		return false;
	}
	descriptor = IOMemoryDescriptor::withAddress(buffer, length,
	    kIODirectionIn);
	if (descriptor == nullptr) {
		IOFreeContiguous(buffer,
		    GTA4L_EMMC_BLOCK_CONSUME_BUFFER_BYTES);
		result->reason = GTA4L_EMMC_BLOCK_CONSUME_REASON_DESC;
		return false;
	}
	address = descriptor->getPhysicalSegment(0, &segmentLength,
	    kIOMemoryMapperNone);
	if ((address == 0) || (segmentLength < (IOByteCount)length)) {
		descriptor->release();
		IOFreeContiguous(buffer,
		    GTA4L_EMMC_BLOCK_CONSUME_BUFFER_BYTES);
		result->reason = GTA4L_EMMC_BLOCK_CONSUME_REASON_DESC;
		return false;
	}
	descriptor->setTag(tag);
	result->attempted = 1;
	status = boot->read(this, start, descriptor, nullptr, &actual);
	descriptor->release();
	result->status = (int32_t)status;
	result->actual = actual;
	if (status != kIOReturnSuccess) {
		result->reason = GTA4L_EMMC_BLOCK_CONSUME_REASON_READ;
	} else if (actual != (UInt64)length) {
		result->reason = GTA4L_EMMC_BLOCK_CONSUME_REASON_SHORT;
	} else {
		gta4l_emmc_block_sha256(buffer, length, result->digest);
	}
	IOFreeContiguous(buffer, GTA4L_EMMC_BLOCK_CONSUME_BUFFER_BYTES);
	return true;
}

struct gta4l_emmc_widthhold_result {
	uint32_t reason;
	uint32_t attempted;
	int32_t status;
	uint64_t actual;
};

/* The widthhold client is a distinct IOService identity for the tagged
 * IOMedia::read() of each two-block case. It owns the contiguous staging
 * buffer and the descriptor per case, and copies the qualified bytes into
 * the caller's observed-window slice before freeing both. */
class Gta4lEmmcWidthholdClient : public IOService {
	OSDeclareDefaultStructors(Gta4lEmmcWidthholdClient)

public:
	bool run(IOMedia *boot, uint64_t start, uint32_t length,
	    uint32_t tag, uint8_t *target,
	    struct gta4l_emmc_widthhold_result *result);
};

OSDefineMetaClassAndStructors(Gta4lEmmcWidthholdClient, IOService)

bool
Gta4lEmmcWidthholdClient::run(IOMedia *boot, uint64_t start,
    uint32_t length, uint32_t tag, uint8_t *target,
    struct gta4l_emmc_widthhold_result *result)
{
	IOMemoryDescriptor *descriptor;
	IOPhysicalAddress address;
	IOByteCount segmentLength = 0;
	UInt64 actual = 0;
	IOReturn status;
	uint8_t *buffer;

	if ((boot == nullptr) || (target == nullptr) ||
	    (result == nullptr)) {
		return false;
	}
	result->reason = GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE;
	result->attempted = 0;
	result->status = 0;
	result->actual = 0;
	buffer = (uint8_t *)IOMallocContiguous(length, PAGE_SIZE, nullptr);
	if (buffer == nullptr) {
		result->reason = GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_ALLOC;
		return false;
	}
	descriptor = IOMemoryDescriptor::withAddress(buffer, length,
	    kIODirectionIn);
	if (descriptor == nullptr) {
		IOFreeContiguous(buffer, length);
		result->reason = GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_DESC;
		return false;
	}
	address = descriptor->getPhysicalSegment(0, &segmentLength,
	    kIOMemoryMapperNone);
	if ((address == 0) || (segmentLength < (IOByteCount)length)) {
		descriptor->release();
		IOFreeContiguous(buffer, length);
		result->reason = GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_DESC;
		return false;
	}
	descriptor->setTag(tag);
	result->attempted = 1;
	status = boot->read(this, start, descriptor, nullptr, &actual);
	descriptor->release();
	result->status = (int32_t)status;
	result->actual = actual;
	if (status != kIOReturnSuccess) {
		result->reason = GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_READ;
	} else if (actual != (UInt64)length) {
		result->reason = GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_SHORT;
	} else {
		memcpy(target, buffer, length);
	}
	IOFreeContiguous(buffer, length);
	return true;
}

struct gta4l_emmc_bulk_result {
	uint32_t reason;
	uint32_t attempted;
	int32_t status;
	uint64_t actual;
};

/* The S2 bulk client owns one persistent contiguous stream buffer and the
 * two fixed-shape descriptors so the sustained loop pays neither an
 * allocation nor a descriptor build per 32 KiB request. It is a distinct
 * IOService identity for the tagged IOMedia::read() calls; the adapter
 * owns the media reference and the report. */
class Gta4lEmmcBulkClient : public IOService {
	OSDeclareDefaultStructors(Gta4lEmmcBulkClient)

public:
	bool allocate(uint32_t length);
	void dispose(void);
	void free() override;
	bool run(IOMedia *boot, uint64_t start, uint32_t length,
	    uint32_t tag, struct gta4l_emmc_bulk_result *result);
	const uint8_t *data() const
	{
		return buffer;
	}
private:
	IOMemoryDescriptor *streamDescriptor = nullptr;
	IOMemoryDescriptor *windowDescriptor = nullptr;
	uint8_t *buffer = nullptr;
	uint32_t bufferLength = 0;
};

OSDefineMetaClassAndStructors(Gta4lEmmcBulkClient, IOService)

bool
Gta4lEmmcBulkClient::allocate(uint32_t length)
{
	IOPhysicalAddress address;
	IOByteCount segmentLength = 0;

	if (buffer != nullptr) {
		return bufferLength >= length;
	}
	if (length == 0u) {
		return false;
	}
	buffer = (uint8_t *)IOMallocContiguous(length, PAGE_SIZE, nullptr);
	if (buffer == nullptr) {
		return false;
	}
	bufferLength = length;
	bzero(buffer, length);
	streamDescriptor = IOMemoryDescriptor::withAddress(buffer,
	    GTA4L_EMMC_BLOCK_BULK_CHUNK_BYTES, kIODirectionIn);
	if (streamDescriptor == nullptr) {
		dispose();
		return false;
	}
	address = streamDescriptor->getPhysicalSegment(0, &segmentLength,
	    kIOMemoryMapperNone);
	if ((address == 0) ||
	    (segmentLength < GTA4L_EMMC_BLOCK_BULK_CHUNK_BYTES)) {
		dispose();
		return false;
	}
	windowDescriptor = IOMemoryDescriptor::withAddress(buffer,
	    GTA4L_EMMC_BLOCK_BULK_WINDOW_BYTES, kIODirectionIn);
	if (windowDescriptor == nullptr) {
		dispose();
		return false;
	}
	address = windowDescriptor->getPhysicalSegment(0, &segmentLength,
	    kIOMemoryMapperNone);
	if ((address == 0) ||
	    (segmentLength < GTA4L_EMMC_BLOCK_BULK_WINDOW_BYTES)) {
		dispose();
		return false;
	}
	return true;
}

void
Gta4lEmmcBulkClient::dispose()
{
	if (streamDescriptor != nullptr) {
		streamDescriptor->release();
		streamDescriptor = nullptr;
	}
	if (windowDescriptor != nullptr) {
		windowDescriptor->release();
		windowDescriptor = nullptr;
	}
	if (buffer != nullptr) {
		IOFreeContiguous(buffer, bufferLength);
		buffer = nullptr;
	}
	bufferLength = 0;
}

void
Gta4lEmmcBulkClient::free()
{
	dispose();
	IOService::free();
}

bool
Gta4lEmmcBulkClient::run(IOMedia *boot, uint64_t start,
    uint32_t length, uint32_t tag,
    struct gta4l_emmc_bulk_result *result)
{
	IOMemoryDescriptor *descriptor;
	UInt64 actual = 0;
	IOReturn status;

	if ((boot == nullptr) || (result == nullptr)) {
		return false;
	}
	result->reason = GTA4L_EMMC_BLOCK_BULK_STAGE_NONE;
	result->attempted = 0;
	result->status = 0;
	result->actual = 0;
	if (buffer == nullptr) {
		result->reason = GTA4L_EMMC_BLOCK_BULK_STAGE_ALLOC;
		return false;
	}
	if (length == GTA4L_EMMC_BLOCK_BULK_CHUNK_BYTES) {
		descriptor = streamDescriptor;
	} else if (length == GTA4L_EMMC_BLOCK_BULK_WINDOW_BYTES) {
		descriptor = windowDescriptor;
	} else {
		result->reason = GTA4L_EMMC_BLOCK_BULK_STAGE_DESC;
		return false;
	}
	if (descriptor == nullptr) {
		result->reason = GTA4L_EMMC_BLOCK_BULK_STAGE_DESC;
		return false;
	}
	descriptor->setTag(tag);
	result->attempted = 1;
	status = boot->read(this, start, descriptor, nullptr, &actual);
	result->status = (int32_t)status;
	result->actual = actual;
	if (status != kIOReturnSuccess) {
		result->reason = GTA4L_EMMC_BLOCK_BULK_STAGE_READ;
	} else if (actual != (UInt64)length) {
		result->reason = GTA4L_EMMC_BLOCK_BULK_STAGE_SHORT;
	}
	return true;
}

class Gta4lEmmcBlock : public IOBlockStorageDevice {
	OSDeclareDefaultStructors(Gta4lEmmcBlock)

public:
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	void free() override;
	const char *windowName(void) const { return windowLabel; }
#if GTA4L_EMMC_BLOCK_VERIFY_BUILT
 	bool verifiedWindowRead(IOMemoryDescriptor *buffer, UInt64 blockNumber,
 	    UInt64 nblks, IOReturn *status, UInt64 *actual);
 	bool ownerReadInto(uint8_t *dest, uint32_t destBytes,
 	    UInt64 blockNumber, uint32_t nblks, IOReturn *status,
 	    UInt64 *actual);
 	bool lifetimeRootFailure(bool verificationMismatch, uint64_t block,
	    IOReturn status);
	void lifetimeRootOffline(void);
	void rootSummary(char *buffer, size_t size) const;
	void speedSummary(uint64_t out[6]) const;
#endif

	unsigned storeMode(void);
	unsigned storeVerify(void);
	int storeOpen(uint64_t blocks, uint64_t *firstLba,
	    const char **why);
	int storeRead(uint64_t relativeBlock, uint32_t blocks,
	    void *destination);
	int storeWrite(uint64_t relativeBlock, uint32_t blocks,
	    const void *source);
	int storeWriteMulti(uint32_t lba, const void *source);
	int storeWriteSector(uint64_t relativeBlock, uint32_t sector,
	    const void *source);
	IOLock *storeGate(void) const { return gate; }
	int storeSync(void);
	unsigned storeGptCheck(void);
	bool discoverUserdata(void);
	bool storeVerifyGpt(void);
	void runScratch(void);
	/* Touch firmware copied from the tablet's vendor partition into the
	 * reserve (Gta4lTouchFirmware.h). Read-only for the kernel. */
	bool touchFirmwareLoad(void);
	bool firmwareRead(uint64_t firstLba, uint32_t blocks, void *destination);
	int touchFirmware(const char *name, const uint8_t **blob,
	    uint32_t *bytes);
	int vendorFirmware(const char *name, const uint8_t **blob,
	    uint32_t *bytes);
	int touchFirmwarePanel(char *out, size_t size);

	/* Opt-in raw log window in userdata's tail reserve (gta4l-log=1). */
	int logStart(void);
	void logFlushNow(bool wait);
	void logPanicFlush(const char *text);
	void logStopNow(void);

	IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block,
	    UInt64 nblks, IOStorageAttributes *attributes,
	    IOStorageCompletion *completion) override;
	IOReturn doEjectMedia() override;
	IOReturn doFormatMedia(UInt64 byteCapacity) override;
	UInt32 doGetFormatCapacities(UInt64 *capacities,
	    UInt32 capacitiesMaxCount) const override;
	char *getVendorString() override;
	char *getProductString() override;
	char *getRevisionString() override;
	char *getAdditionalDeviceInfoString() override;
	IOReturn reportBlockSize(UInt64 *blockSize) override;
	IOReturn reportEjectability(bool *isEjectable) override;
	IOReturn reportMaxValidBlock(UInt64 *maxBlock) override;
	IOReturn reportMediaState(bool *mediaPresent,
	    bool *changedState) override;
	IOReturn reportRemovability(bool *isRemovable) override;
	IOReturn reportWriteProtection(bool *isWriteProtected) override;
	IOReturn doSynchronizeCache() override;
	IOReturn getWriteCacheState(bool *enabled) override;
	IOReturn setWriteCacheState(bool enabled) override;
	IOReturn doUnmap(IOBlockStorageDeviceExtent *extents,
	    UInt32 extentsCount, IOStorageUnmapOptions options) override;
	IOReturn doSynchronize(UInt64 block, UInt64 nblks,
	    IOStorageSynchronizeOptions options) override;
	IOReturn doGetProvisionStatus(UInt64 block, UInt64 nblks,
	    UInt32 *extentsCount,
	    IOBlockStorageProvisionDeviceExtent *extents,
	    IOStorageGetProvisionStatusOptions options) override;

private:
	struct qual_capture {
		bool pending;
		bool active;
		bool captured;
		bool ambiguous;
		uint64_t block;
		uint32_t nblks;
		uint32_t bytes;
		uint32_t copied;
		uint32_t matches;
		uint32_t mismatch_valid;
		uint32_t mismatch_offset;
		uint32_t completed;
		int result;
		uint32_t cmd17;
		uint32_t cmd18;
		uint32_t cmd18_blocks;
		uint32_t stops;
		uint32_t stop_failures;
		int32_t last_stop_result;
	};

	struct qual_result {
		uint32_t attempted;
		uint32_t ok;
		uint32_t reason;
		uint32_t bytes;
		uint32_t mismatch_valid;
		uint32_t mismatch_offset;
		uint32_t matches;
		uint32_t cmd18;
		uint32_t cmd17;
		uint32_t stops;
		uint32_t stop_failures;
	};

	static void reportEntry(void *context, wait_result_t waitResult);
	static void watchdogEntry(void *context, wait_result_t waitResult);
	static int readBlockCallback(void *context, uint64_t block,
	    void *buffer);
	static int readMultiCallback(void *context, uint64_t block,
	    uint32_t count, void *buffer,
	    struct gta4l_emmc_block_multi_result *result);
	static uint32_t copyOutCallback(void *context, uint32_t offset,
 	    const void *source, uint32_t length);

	bool initializeHardware(void);
	void irqAttach(void);
	void irqReport(bool periodic);
	bool claimTerminal(void);
	void panicWithReport(void);
	void panicWithReportNoGate(void);
	void notifyOfflineOnce(void);
	void finishReport(bool wait);
	bool acquireWidthGate(uint32_t timeoutMs);
	void fillDriverReport(void);
	void fillWatchdogReport(void);
	bool snapshotReport(struct gta4l_emmc_block_report *target, bool wait);
	bool readQualificationReference(void);
	void qualifyMediaRead(IOMedia *media, uint32_t blocks,
	    struct qual_result *out);
	void runReport(void);
	void runPartitionObservation(void);
	void runPartitionComparison(void);
	void partmapReportFailure(uint32_t reason);
	void partmapReportCancel(void);
	void partmapHandleRead(uint32_t status);
	void partmapPublishGpt(void);
	void releasePartmapMedia(void);
	void closePartmapWhole(void);
	uint64_t partmapElapsedMs(void);
	uint32_t readPartmapSectors(IOMedia *media, uint64_t lba,
	    uint32_t blocks, uint8_t *buffer);
	IOMedia *findExactWholeMedia(uint32_t *count);
	IOService *findGuidScheme(IOMedia *whole);
	uint32_t snapshotPartitionMedia(IOService *scheme, IOMedia *whole,
	    uint32_t *propErrors, uint32_t *nested);
	IOMedia *findPartitionMedia(uint64_t base, uint64_t size,
	    uint32_t *count);
	IOMedia *waitUserdataMedia(uint32_t *count, uint32_t *waitedMs,
	    int32_t *reason);
	void runPartitionRead(void);
	void releasePartreadMedia(void);
	void partreadReportFailure(uint32_t reason);
	void partreadReportCancel(void);
	uint64_t partreadElapsedMs(void);
	void runDeblock(void);
	void releaseDeblockMedia(void);
	void deblockReportFailure(uint32_t reason);
	void deblockReportCancel(void);
	uint64_t deblockElapsedMs(void);
	void runBreakup(void);
	void releaseBreakupMedia(void);
	void breakupReportFailure(uint32_t reason);
	void breakupReportCancel(void);
	uint64_t breakupElapsedMs(void);
	void breakupObserve(IOMemoryDescriptor *buffer, UInt64 block,
	    UInt64 nblks);
	void runSweep(void);
	void releaseSweepMedia(void);
	void sweepReportFailure(uint32_t reason);
	void sweepReportCancel(void);
	uint64_t sweepElapsedMs(void);
	void sweepObserve(IOMemoryDescriptor *buffer, UInt64 block,
	    UInt64 nblks);
	int readSweepReference(uint64_t firstBlock, uint32_t blocks,
	    uint32_t *readBytes, int32_t *failStatus);
	void runConsume(void);
	void releaseConsumeMedia(void);
	void consumeReportFailure(uint32_t reason);
	void consumeReportCancel(void);
	bool consumeObserve(IOMemoryDescriptor *buffer, UInt64 block,
	    UInt64 nblks);
	uint64_t consumeElapsedMs(void);
	void runWidth(void);
	bool readWidthWindow(uint8_t *target, uint32_t *status,
	    uint64_t *actual, uint32_t *subrequests, uint32_t *blocks,
	    uint32_t *max, bool *stopOk);
	void widthRecordSwitch(const struct gta4l_emmc_bus_result *bus);
	void widthRecordRevert(const struct gta4l_emmc_bus_result *bus);
	void widthLatchFailure(uint32_t stage, int32_t status,
	    uint64_t actual, const uint8_t *digest);
	void widthReportCancel(void);
	bool widthAttemptRevert(void);
	void runWidthhold(void);
	uint32_t widthholdDiscoverMedia(void);
	bool readWidthholdReference(void);
	uint64_t widthholdElapsedMs(void);
	uint32_t widthholdCaseCount(void) const;
	uint32_t widthholdReadCase(IOMedia *boot, uint32_t index,
	    uint8_t *slice, uint32_t *status, uint64_t *actual,
	    uint32_t *subrequests, uint32_t *blocks, uint32_t *max,
	    bool *shapeOk);
	void widthholdRecordSwitch(const struct gta4l_emmc_bus_result *bus);
	void widthholdRecordRevert(const struct gta4l_emmc_bus_result *bus);
	void widthholdLatchFailure(uint32_t stage, int32_t status,
	    uint64_t actual, const uint8_t *digest);
	void widthholdLatchPartDiag(uint32_t diag);
	void widthholdFatal(uint32_t reason, int32_t status);
	void widthholdReportCancel(void);
	bool widthholdAttemptRevert(void);
	bool widthholdSynchronousRecover(void);
	void speedRecordHs(const struct gta4l_emmc_hs_result *hs);
	void speedRecordSwitch(const struct gta4l_emmc_bus_result *bus,
	    uint32_t bits, bool fallback);
	void speedRecordRevert(void);
	void speedLatchFailure(uint32_t stage, int32_t status);
	bool speedRecover(void);
	void speedFatal(uint32_t stage, int32_t status);
	void runSpeed(void);
	bool runBulk(void);
	bool runWindows(void);
	bool runVerify(IOMedia *media,
	    const struct gta4l_emmc_block_manifest *manifest);
	bool runVread(Gta4lEmmcBlock **pending,
	    const struct gta4l_emmc_block_manifest *manifest);
#if GTA4L_EMMC_BLOCK_VERIFY_BUILT
	bool verifyRange(const struct vr_view *view, IOMedia *media,
	    const struct gta4l_emmc_block_window *window,
	    uint64_t start, uint64_t end, uint32_t *blocks,
	    uint32_t *failBlock);
#endif
	bool configureWindow(Gta4lEmmcBlock *owner, const char *name,
	    uint64_t absolute, uint64_t bytes);
	bool startWindow(IOService *provider);
	bool waitWindowMedia(Gta4lEmmcBlock *window,
	    uint8_t uuid[GTA4L_EMMC_BLOCK_WINDOWS_UUID_BYTES],
	    uint32_t waitMs, uint32_t *diag, uint32_t *polls,
	    uint32_t *elapsedMs);
	bool windowsRead(IOMedia *media, uint64_t offset, uint32_t bytes,
	    uint8_t *buffer);
	bool windowsReadStatus(IOMedia *media, uint64_t offset,
	    uint32_t bytes, uint8_t *buffer, IOReturn *statusOut,
	    UInt64 *actualOut);
	bool windowsHashEdge(IOMedia *media, uint64_t offset,
	    uint8_t digest[GTA4L_EMMC_BLOCK_WINDOWS_SHA256_BYTES],
	    int32_t *reason);
	uint64_t windowsElapsedMs(void);
	bool runSmmuGate(void);
	bool runSmmuPostDma(void);
	bool dmaAllocate(void);
	void dmaRelease(void);
	bool dmaCacheStore(uint32_t bytes);
	bool dmaCacheFlush(uint32_t bytes);
	void dmaDiagCapture(const struct gta4l_emmc_adma_result *result);
	bool dmaRead(uint32_t lba, uint32_t blocks, uint32_t bytes);
	bool dmaReadLocked(uint32_t lba, uint32_t blocks, uint32_t bytes);
	bool dmaCompare(void);
	void releaseBulkMedia(void);
	bool bulkRead(IOMedia *boot, uint64_t firstBlock,
	    uint64_t byteOffset, uint32_t length, uint32_t blocks,
	    uint32_t tag, struct gta4l_emmc_bulk_result *result);
	uint64_t bulkElapsedMs(void);
	bool bulkObserve(IOMemoryDescriptor *buffer, UInt64 block,
	    UInt64 nblks);
	bool widthholdObserve(IOMemoryDescriptor *buffer, UInt64 block,
	    UInt64 nblks);
	void releaseWidthholdMedia(void);
	IOMedia *findWholeMedia(void);
	uint32_t countPartitions(void);
	bool ancestryContains(IOService *service) const;
	void copyContent(char *destination, const char *source) const;

	IOLock *gate = nullptr;
	IOLock *reportLock = nullptr;
	int32_t storeModeValue = -1;
	int32_t storeVerifyValue = -1;
	uint32_t storeArmed = 0;
	uint32_t storeCacheCtrl = 0xffffffffu;
	uint32_t storeCacheSize = 0xffffffffu;
	bool storeWriteFailed = false;
	bool storeMultiWrite = true;
	struct gta4l_emmc_store_plan storePlan = {};
	/* gta4l-log: the window, its record buffer and the flush state. */
	static void logEntry(void *context, wait_result_t waitResult);
	bool logFlushLocked(void);
	bool logWrite(uint64_t lba, const uint8_t *block, uint32_t *reason);
	/* Set only by logPanicFlush: the other CPUs are stopped, so the flush takes no lock. */
	bool logPanic = false;
	IOLock *logLock = nullptr;
	struct gta4l_log_plan logPlan = {};
	uint8_t *logBlock = nullptr;
	uint32_t logGeneration = 0;
	uint32_t logSeq = 0;
	uint32_t logNextOff = 0;
	uint32_t logFailures = 0;
	bool logStarted = false;
	bool logFailed = false;
	volatile bool logArmed = false;
	uint32_t logDeadline = 0;
	thread_t logThread = nullptr;
	/* Touch-firmware container: the header block stays resident so the
	 * touch thread can name an entry without another media read. */
	struct gta4l_touch_fw_plan fwPlan = {};
	struct gta4l_touch_fw_header fwHeader = {};
	uint8_t *fwHeaderBlock = nullptr;
	uint8_t *fwBlob = nullptr;
	uint32_t fwBlobBytes = 0;
	uint32_t fwBlobAllocBytes = 0;
	bool fwHeaderValid = false;
	struct gta4l_emmc_platform platform;
	struct gta4l_emmc_host host;
	struct gta4l_emmc_block block;
	struct gta4l_emmc_block_io io;
	IOMemoryDescriptor *requestBuffer = nullptr;
	uint8_t *requestKernelBuffer = nullptr;
	uint32_t requestKernelBytes = 0;
	uint8_t *chunk = nullptr;
	uint32_t capacityBlocks = 0;
	/* Live userdata bounds from the verified GPT, in 512-byte sectors.
	 * Zero until discoverUserdata() accepts the table. The SM-T505N
	 * constants in the header are only the host test fixture. */
	uint64_t userdataFirstLba = 0;
	uint64_t userdataBlocks = 0;
	bool userdataValid = false;
	/* super and vendor, from the same GPT; the touch firmware reader uses
	 * them when userdata holds no container. */
	uint64_t superFirstLba = 0;
	uint64_t superSectors = 0;
	bool superValid = false;
	/* gta4l-emmc-gpt-line=1 leaves the windows path after discovery so a
	 * later diagnostic can report the bounds without a panic here. */
	bool gptLineExit = false;
	/* Last failing step of discoverUserdata(), for gta4l-emmc-gpt=1. */
	uint32_t userdataStage = 0;
	bool chunkedMode = false;
	volatile bool online = false;
	volatile bool reportCancel = false;
	volatile bool reportDone = false;
	bool terminalClaimed = false;
	bool reportMode = false;
	bool partObsMode = false;
	bool partCmpMode = false;
	bool partReadMode = false;
	bool partmapWholeOpen = false;
	IOMedia *partmapWhole = nullptr;
	IOService *partmapScheme = nullptr;
	uint64_t partmapReadStart = 0;
	uint8_t partmapPmbr[GTA4L_EMMC_BLOCK_BYTES];
	uint8_t partmapHeader[GTA4L_EMMC_BLOCK_BYTES];
	struct gta4l_emmc_block_partmap_scratch *partmapScratch = nullptr;
	uint8_t *partmapDma = nullptr;
	uint64_t partreadReadStart = 0;
	uint8_t *partreadBuffer = nullptr;
	IOMedia *partreadWhole = nullptr;
	IOMedia *partreadBoot = nullptr;
	bool partreadWholeOpen = false;
	bool partreadBootOpen = false;
	bool deblockMode = false;
	uint64_t deblockReadStart = 0;
	uint8_t *deblockBuffer = nullptr;
	IOMedia *deblockWhole = nullptr;
	IOMedia *deblockBoot = nullptr;
	bool deblockWholeOpen = false;
	bool deblockBootOpen = false;
	bool breakupMode = false;
	uint64_t breakupReadStart = 0;
	uint8_t *breakupBuffer = nullptr;
	IOMedia *breakupWhole = nullptr;
	IOMedia *breakupBoot = nullptr;
	bool breakupWholeOpen = false;
	bool breakupBootOpen = false;
	bool breakupActive = false;
	uint32_t breakupActiveTag = 0;
	uint64_t breakupActiveFirst = 0;
	uint64_t breakupActiveNext = 0;
	uint64_t breakupActiveEnd = 0;
	uint32_t breakupActiveSubrequests = 0;
	uint32_t breakupActiveMax = 0;
	uint32_t breakupObservedSubrequests = 0;
	uint32_t breakupObservedBlocks = 0;
	uint32_t breakupObservedMax = 0;
	uint32_t breakupObservedOrder = 0;
	uint32_t breakupObservedForeign = 0;
	bool sweepMode = false;
	uint64_t sweepReadStart = 0;
	uint8_t *sweepBuffer = nullptr;
	uint8_t *sweepReference = nullptr;
	IOMedia *sweepWhole = nullptr;
	IOMedia *sweepBoot = nullptr;
	bool sweepWholeOpen = false;
	bool sweepBootOpen = false;
	bool sweepActive = false;
	uint32_t sweepActiveTag = 0;
	uint64_t sweepActiveFirst = 0;
	uint64_t sweepActiveNext = 0;
	uint64_t sweepActiveEnd = 0;
	uint32_t sweepActiveSubrequests = 0;
	uint32_t sweepActiveMax = 0;
	uint32_t sweepObservedSubrequests = 0;
	uint32_t sweepObservedBlocks = 0;
	uint32_t sweepObservedMax = 0;
	uint32_t sweepObservedOrder = 0;
	uint32_t sweepObservedForeign = 0;
	bool consumeMode = false;
	Gta4lEmmcConsumer *consumeClient = nullptr;
	IOMedia *consumeWhole = nullptr;
	IOMedia *consumeBoot = nullptr;
	bool consumeWholeOpen = false;
	bool consumeBootOpen = false;
	bool consumeActive = false;
	bool consumeInFlight = false;
	uint32_t consumeActiveTag = 0;
	uint64_t consumeActiveFirst = 0;
	uint64_t consumeActiveBlocks = 0;
	uint64_t consumeActiveEnd = 0;
	uint32_t consumeObservedSubrequests = 0;
	uint32_t consumeObservedBlocks = 0;
	uint32_t consumeObservedMax = 0;
	uint32_t consumeObservedOrder = 0;
	uint32_t consumeObservedForeign = 0;
	uint32_t consumeCreditedC18 = 0;
	uint32_t consumeCreditedC18b = 0;
	uint32_t consumeCreditedStops = 0;
	uint64_t consumeReadStart = 0;
	bool widthMode = false;
	bool widthCaptureActive = false;
	uint8_t *widthCaptureBuffer = nullptr;
	uint32_t widthCaptureCopied = 0;
	uint8_t widthBaseline[GTA4L_EMMC_EXT_CSD_BYTES];
	uint8_t *widthReference = nullptr;
	uint8_t *widthObserved = nullptr;
	uint8_t widthReferenceDigest[32];
	uint8_t widthObservedDigest[32];
	struct gta4l_emmc_bus_result widthSwitch;
	struct gta4l_emmc_bus_result widthRevert;
	int32_t widthRevertStatus = 0;
	uint32_t widthRefStatus = 0;
	uint64_t widthRefActual = 0;
	uint32_t widthRefSubrequests = 0;
	uint32_t widthRefBlocks = 0;
	uint32_t widthRefMax = 0;
	bool widthRefStopOk = false;
	uint32_t widthFailStage =
	    GTA4L_EMMC_BLOCK_WIDTH_REASON_NONE;
	int32_t widthFailStatus = 0;
	uint64_t widthFailActual = 0;
	uint8_t widthFailDigest[16];
	bool widthholdMode = false;
	bool widthpubMode = false;
	bool speedMode = false;
	bool bulkMode = false;
	bool dmaMode = false;
	bool liveMode = false;
	bool slowMode = false;
	bool windowsMode = false;
	bool verifyMode = false;
	bool rootMode = false;
	bool vreadMode = false;
	/* S5z37 follow-up: opt-in verified-read run cache; off is the S5z36
	 * per-group read, which measured faster on the device. */
	bool runCacheMode = false;
	/* gta4l-emmc-irq=1 attached the SDHC interrupt; irqOffLogged reports
	 * once when the core turns it off after lost interrupts. */
	bool irqMode = false;
	bool irqOffLogged = false;
	bool rootErrorLatched = false;
	bool rootOfflineNotified = false;
	uint32_t rootErrors = 0;
	uint32_t rootRecoveries = 0;
	uint64_t rootPublishedTicks = 0;
	uint32_t liveErrors = 0;
	uint32_t liveRecoveries = 0;
	uint32_t liveNotified = 0;
	bool offlineNotified = false;
	uint8_t *speedWindow = nullptr;
	uint8_t speedBaseline[GTA4L_EMMC_EXT_CSD_BYTES];
	struct gta4l_emmc_hs_result speedHs;
	struct gta4l_emmc_bus_result speedSwitch;
	struct gta4l_emmc_bus_result speedFallback;
	struct gta4l_emmc_recover_result speedRevert;
	int32_t speedRecoverStatus = 0;
	uint32_t speedControl = 0;
	bool speedBaseValid = false;
	uint32_t speedFailStage =
	    GTA4L_EMMC_BLOCK_SPEED_STAGE_NONE;
	int32_t speedFailStatus = 0;
	/* First host failure tuple captured before speedRecover() clears it. */
	uint32_t speedFailValid = 0;
	uint32_t speedFailIndex = 0;
	uint32_t speedFailError = 0;
	uint32_t speedFailNormal = 0;
	uint32_t speedFailPresent = 0;
	uint32_t speedFailStep = 0;
	bool speedGateTimedOut = false;
	uint32_t speedClockHz = GTA4L_EMMC_BLOCK_CLOCK_HZ;
	bool speedTimingActive = false;
	uint64_t speedCoreTicks = 0;
	uint64_t speedBusTicks = 0;
	uint64_t speedIoTicks = 0;
	uint8_t *widthholdReference = nullptr;
	uint8_t *widthholdObserved = nullptr;
	uint8_t widthholdReferenceDigest[32];
	uint8_t widthholdObservedDigest[32];
	struct gta4l_emmc_bus_result widthholdSwitch;
	struct gta4l_emmc_bus_result widthholdRevert;
	int32_t widthholdRevertStatus = 0;
	uint32_t widthholdRefStatus = 0;
	uint64_t widthholdRefActual = 0;
	uint32_t widthholdRefSubrequests = 0;
	uint32_t widthholdRefBlocks = 0;
	uint32_t widthholdRefMax = 0;
	uint32_t widthholdRefChunks = 0;
	uint32_t widthholdRefStops = 0;
	uint32_t widthholdRefStopFail = 0;
	bool widthholdRefStopOk = false;
	uint32_t widthholdFailStage =
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE;
	int32_t widthholdFailStatus = 0;
	uint32_t widthholdFailActual = 0;
	uint32_t widthholdFailIndex = 0;
	uint32_t widthholdFailStart = 0;
	uint32_t widthholdFailLength = 0;
	uint32_t widthholdFailSpan = 0;
	uint32_t widthholdFailBlocks = 0;
	uint32_t widthholdFailMax = 0;
	uint32_t widthholdCaseIndex = 0;
	uint32_t widthholdCaseStart = 0;
	uint32_t widthholdCaseLength = 0;
	uint32_t widthholdCaseSpan = 0;
	uint32_t widthholdCaseBlocks = 0;
	uint32_t widthholdCaseMax = 0;
	uint8_t widthholdFailDigest[16];
	IOMedia *widthholdWhole = nullptr;
	IOMedia *widthholdBoot = nullptr;
	Gta4lEmmcWidthholdClient *widthholdClient = nullptr;
	bool widthholdBootOpen = false;
	bool widthholdActive = false;
	bool widthholdInFlight = false;
	bool widthholdGateTimedOut = false;
	uint32_t widthholdActiveTag = 0;
	uint64_t widthholdActiveFirst = 0;
	uint64_t widthholdActiveEnd = 0;
	uint32_t widthholdActiveBlocks = 0;
	uint32_t widthholdObservedSubrequests = 0;
	uint32_t widthholdObservedBlocks = 0;
	uint32_t widthholdObservedMax = 0;
	uint32_t widthholdObservedOrder = 0;
	uint32_t widthholdObservedForeign = 0;
	uint32_t widthholdCreditedC18 = 0;
	uint32_t widthholdCreditedC18b = 0;
	uint32_t widthholdCreditedStops = 0;
	uint32_t widthholdStopFailures = 0;
	uint64_t widthholdReadStart = 0;
	Gta4lEmmcBulkClient *bulkClient = nullptr;
	uint8_t *bulkReference = nullptr;
	IOMedia *windowsUserdata = nullptr;
	bool windowsUserdataOpen = false;
	uint8_t *windowsManifest = nullptr;
	uint8_t *windowsChunk = nullptr;
	uint64_t windowsReadStart = 0;
	bool windowsReadStarted = false;
	uint32_t windowsReadChunks = 0;
	bool windowRole = false;
	Gta4lEmmcBlock *windowOwner = nullptr;
	IOLock *verifyLock = nullptr;
	struct gta4l_emmc_block_verify_span verifySpans[
	    GTA4L_EMMC_BLOCK_VERIFY_MAX_SPANS];
	/* S5z37: direct-mapped run cache and run-history ring. A miss reads
	 * the request's own spans; once a run has been seen twice (hot), a
	 * miss reads the whole run so the next requests in it are served from
	 * RAM. Random access never repeats a run, so it never pays for
	 * readahead. */
	uint8_t *runCache[GTA4L_EMMC_BLOCK_RUN_SLOTS] = {};
	uint64_t runCacheStart[GTA4L_EMMC_BLOCK_RUN_SLOTS] = {};
	uint32_t runCacheBytes[GTA4L_EMMC_BLOCK_RUN_SLOTS] = {};
	uint64_t runHistory[GTA4L_EMMC_BLOCK_RUN_HISTORY] = {};
	uint32_t runHistoryNext = 0;
	uint64_t windowBaseBlock = 0;
	char windowLabel[GTA4L_EMMC_BLOCK_WINDOWS_NAME_BYTES] = {};
	uint64_t bulkReadStart = 0;
	bool bulkActive = false;
	bool bulkInFlight = false;
	uint32_t bulkActiveTag = 0;
	uint64_t bulkActiveFirst = 0;
	uint64_t bulkActiveEnd = 0;
	uint32_t bulkActiveBlocks = 0;
	uint32_t bulkObservedSubrequests = 0;
	uint32_t bulkObservedBlocks = 0;
	uint32_t bulkObservedMax = 0;
	uint32_t bulkObservedOrder = 0;
	uint32_t bulkObservedForeign = 0;
	uint8_t *dmaTable = nullptr;
	uint8_t *dmaBuffer = nullptr;
	bool dmaTablePrepared = false;
	bool dmaBufferPrepared = false;
	uint8_t *dmaPio = nullptr;
	IOMemoryDescriptor *dmaTableDescriptor = nullptr;
	IOMemoryDescriptor *dmaBufferDescriptor = nullptr;
	uint32_t dmaTablePhysical = 0;
	uint32_t dmaBufferPhysical = 0;
	uint32_t dmaEntries = 0;
	uint32_t dmaCmpPass = 0;
	uint32_t dmaCmpTotal = 0;
	uint32_t dmaChunks = 0;
	uint32_t dmaBytes = 0;
	uint32_t dmaFails = 0;
	uint32_t dmaBudget = 0;
	uint64_t dmaRequests = 0;
	uint64_t dmaBlocks = 0;
	bool dmaEnabled = false;
	uint64_t dmaTicks = 0;
	uint64_t dmaDat = 0;
	uint32_t smmuCbBase = 0;
	uint32_t smmuCbIndex = 0xffffffffu;
	uint32_t widthCaptureLimit =
	    GTA4L_EMMC_BLOCK_WIDTH_CASE_BYTES;
	bool registered = false;
	bool reportStarted = false;
	thread_t reportThread = nullptr;
	thread_t watchdogThread = nullptr;
	uint8_t baseline[GTA4L_EMMC_BLOCK_BYTES];
	uint32_t baselineSum = 0;
	bool baselineValid = false;
	uint8_t qualReference[GTA4L_EMMC_BLOCK_QUAL_BYTES];
	bool qualReferenceValid = false;
	uint8_t qualRead[GTA4L_EMMC_BLOCK_QUAL_BYTES];
	struct qual_capture qualCapture;
	struct gta4l_emmc_block_report report;
	struct gta4l_emmc_block_report *watchdogReport = nullptr;
	char *reportBuffer = nullptr;
	char *watchdogBuffer = nullptr;
	char mediaContent[GTA4L_EMMC_BLOCK_CONTENT_BYTES];
	char partContent[GTA4L_EMMC_BLOCK_PART_REPORT]
	    [GTA4L_EMMC_BLOCK_CONTENT_BYTES];
};

static_assert(sizeof(Gta4lEmmcBlock) <= (16u * 1024u),
    "Gta4lEmmcBlock must fit the kalloc safe allocation size");

OSDefineMetaClassAndStructors(Gta4lEmmcBlock, IOBlockStorageDevice)

static Gta4lEmmcBlock *gta4l_touchfw_owner = nullptr;

#if defined(XNU_NATIVE_RAM_BLOCK) && XNU_NATIVE_RAM_BLOCK
static Gta4lEmmcBlock *gta4l_store_owner = nullptr;
/* RamBlock turns any store open refusal into the Data-mount panic, whose
 * text carries rootSummary. Record why here so that panic names the check
 * instead of only st=0. Fixed buffers, written once per open, safe to read
 * from panic context. */
static char g_store_why[24] = "none";
static uint32_t g_store_open_calls;
static uint32_t g_store_open_mode = 0xffu;
#endif

/* The log window is independent of gta4l-data-persist: a boot with the store
 * off still keeps its full msgbuf, and the deadline panic can flush it. */
static Gta4lEmmcBlock *gta4l_log_owner = nullptr;

/* Close the store before the last stats sample so the audit and the header
 * describe the same instant. The latch stops new writes; the bounded gate
 * drain lets the command in flight finish and count, then guarantees that no
 * later command starts. A timeout still publishes the sample (lk=0); the
 * latch alone already keeps every later write out. */
#define GTA4L_STATS_DRAIN_MS 2000u

static void
gta4l_stats_freeze(void)
{
	uint32_t drained = 1u;

	__atomic_store_n(&g_store_panic_latched, 1u, __ATOMIC_RELEASE);
#if defined(XNU_NATIVE_RAM_BLOCK) && XNU_NATIVE_RAM_BLOCK
	{
		Gta4lEmmcBlock *owner = gta4l_store_owner;
		uint32_t waited = 0u;

		if ((owner != nullptr) && (owner->storeGate() != nullptr)) {
			uint64_t start = gta4l_stats_now_us();

			drained = 0u;
			while ((waited < GTA4L_STATS_DRAIN_MS) &&
			    ((gta4l_stats_now_us() - start) <
			    (uint64_t)GTA4L_STATS_DRAIN_MS * 1000u)) {
				if (IOLockTryLock(owner->storeGate())) {
					IOLockUnlock(owner->storeGate());
					drained = 1u;
					break;
				}
				IOSleep(1);
				waited++;
			}
		}
	}
#endif
	__atomic_store_n(&g_store_freeze_drained, drained, __ATOMIC_RELEASE);
}

static uint8_t
gta4l_emmc_block_read8(void *context, uint32_t space, uint32_t offset)
{
	struct gta4l_emmc_platform *platform =
	    static_cast<struct gta4l_emmc_platform *>(context);

	return gta4l_emmc_platform_read8(platform, space, offset);
}

static uint16_t
gta4l_emmc_block_read16(void *context, uint32_t space, uint32_t offset)
{
	struct gta4l_emmc_platform *platform =
	    static_cast<struct gta4l_emmc_platform *>(context);

	return gta4l_emmc_platform_read16(platform, space, offset);
}

static uint32_t
gta4l_emmc_block_read32(void *context, uint32_t space, uint32_t offset)
{
	struct gta4l_emmc_platform *platform =
	    static_cast<struct gta4l_emmc_platform *>(context);

	return gta4l_emmc_platform_read32(platform, space, offset);
}

static void
gta4l_emmc_block_write8(void *context, uint32_t space, uint32_t offset,
    uint8_t value)
{
	struct gta4l_emmc_platform *platform =
	    static_cast<struct gta4l_emmc_platform *>(context);

	gta4l_emmc_platform_write8(platform, space, offset, value);
}

static void
gta4l_emmc_block_write16(void *context, uint32_t space, uint32_t offset,
    uint16_t value)
{
	struct gta4l_emmc_platform *platform =
	    static_cast<struct gta4l_emmc_platform *>(context);

	gta4l_emmc_platform_write16(platform, space, offset, value);
}

static void
gta4l_emmc_block_write32(void *context, uint32_t space, uint32_t offset,
    uint32_t value)
{
	struct gta4l_emmc_platform *platform =
	    static_cast<struct gta4l_emmc_platform *>(context);

	gta4l_emmc_platform_write32(platform, space, offset, value);
}

static void
gta4l_emmc_block_barrier(void *context)
{
	(void)context;
	gta4l_emmc_platform_barrier();
}

static void
gta4l_emmc_block_delay(void *context, uint32_t microseconds)
{
	struct gta4l_emmc_platform *platform =
	    static_cast<struct gta4l_emmc_platform *>(context);

	gta4l_emmc_platform_delay_us(platform, microseconds);
}

static void
gta4l_emmc_block_log(void *context, uint32_t event, uint32_t a, uint32_t b)
{
	(void)context;
	(void)event;
	(void)a;
	(void)b;
}

static uint64_t
gta4l_emmc_block_counter(void *context)
{
	(void)context;
	return gta4l_emmc_platform_counter();
}

static int
gta4l_emmc_block_irq_begin(void *context, uint32_t *sequence)
{
	struct gta4l_emmc_platform *platform =
	    static_cast<struct gta4l_emmc_platform *>(context);

	return gta4l_emmc_platform_irq_begin(platform, sequence);
}

static int
gta4l_emmc_block_irq_wait(void *context, uint32_t sequence,
    uint32_t timeout_us)
{
	struct gta4l_emmc_platform *platform =
	    static_cast<struct gta4l_emmc_platform *>(context);

	return gta4l_emmc_platform_irq_wait(platform, sequence, timeout_us);
}

static const struct gta4l_emmc_ops gta4l_emmc_block_platform_ops = {
	.read8 = gta4l_emmc_block_read8,
	.read16 = gta4l_emmc_block_read16,
	.read32 = gta4l_emmc_block_read32,
	.write8 = gta4l_emmc_block_write8,
	.write16 = gta4l_emmc_block_write16,
	.write32 = gta4l_emmc_block_write32,
	.barrier = gta4l_emmc_block_barrier,
	.delay_us = gta4l_emmc_block_delay,
	.log = gta4l_emmc_block_log,
	.counter = gta4l_emmc_block_counter,
	.irq_begin = gta4l_emmc_block_irq_begin,
	.irq_wait = gta4l_emmc_block_irq_wait,
};

int
Gta4lEmmcBlock::readBlockCallback(void *context, uint64_t blockNumber,
    void *buffer)
{
	Gta4lEmmcBlock *self = static_cast<Gta4lEmmcBlock *>(context);
	int result;

	result = gta4l_emmc_read_block(&self->host, blockNumber, buffer);
	if (self->qualCapture.active) {
		self->qualCapture.cmd17++;
	}
	return result;
}

int
Gta4lEmmcBlock::readMultiCallback(void *context, uint64_t blockNumber,
    uint32_t count, void *buffer, struct gta4l_emmc_block_multi_result *result)
{
	Gta4lEmmcBlock *self = static_cast<Gta4lEmmcBlock *>(context);
	struct gta4l_emmc_multi_result multi;
	uint64_t startTicks = 0;
	uint32_t bytes;
	bool usedDma = false;
	bool dmaOk;
	int rc = GTA4L_EMMC_OK;

	if (self->speedTimingActive) {
		startTicks = gta4l_emmc_platform_counter();
	}
	bytes = count * GTA4L_EMMC_BLOCK_BYTES;
	if (self->dmaEnabled && (buffer != nullptr) &&
	    (count > 1u) && (count <= GTA4L_EMMC_BLOCK_MAX_BLOCKS) &&
	    (bytes <= GTA4L_EMMC_BLOCK_BULK_CHUNK_BYTES)) {
		/* The diagnostic comparison qualified this bounce-buffer
		 * path. The caller already holds the one controller gate
		 * through doAsyncReadWrite; dmaReadLocked records that
		 * ownership for the host gate witness. */
		self->dmaRequests++;
		self->dmaBlocks += count;
		dmaOk = self->dmaReadLocked((uint32_t)blockNumber, count,
		    bytes);
		if (self->speedTimingActive) {
			self->speedCoreTicks +=
			    gta4l_emmc_platform_counter() - startTicks;
		}
		if (!dmaOk) {
			/* A transport or maintenance failure latches DMA
			 * off for every later request. The failed request
			 * keeps its own failure result; it is not retried
			 * as PIO inside this verdict. */
			self->dmaEnabled = false;
			return GTA4L_EMMC_ERR_ADMA;
		}
		memcpy(buffer, self->dmaBuffer, bytes);
		usedDma = true;
		multi.transport_result = GTA4L_EMMC_OK;
		multi.requested_blocks = count;
		multi.completed_blocks = count;
		multi.stop_attempted = 1;
		multi.stop_result = GTA4L_EMMC_OK;
	}
	if (!usedDma) {
		rc = gta4l_emmc_read_multi_result(&self->host, blockNumber,
		    count, buffer, &multi);
		if (self->speedTimingActive) {
			self->speedCoreTicks +=
			    gta4l_emmc_platform_counter() - startTicks;
		}
	}
	result->transport_result = multi.transport_result;
	result->requested_blocks = multi.requested_blocks;
	result->completed_blocks = multi.completed_blocks;
	result->stop_attempted = (multi.stop_attempted != 0) ? 1u : 0u;
	result->stop_result = multi.stop_result;
	if (self->qualCapture.active) {
		self->qualCapture.cmd18++;
		self->qualCapture.cmd18_blocks += count;
		if (result->stop_attempted != 0) {
			self->qualCapture.stops++;
			if (result->stop_result != 0) {
				self->qualCapture.stop_failures++;
			}
		}
		self->qualCapture.last_stop_result = result->stop_result;
	}
	/* The portable callback contract distinguishes execution from
	 * refusal: zero means result is a valid outcome record even when
	 * the data phase or stop failed. Only the pre-command argument
	 * refusal keeps a nonzero return. */
	if (rc == GTA4L_EMMC_ERR_ARG) {
		return rc;
	}
	return 0;
}

uint32_t
Gta4lEmmcBlock::copyOutCallback(void *context, uint32_t offset,
    const void *source, uint32_t length)
{
	Gta4lEmmcBlock *self = static_cast<Gta4lEmmcBlock *>(context);
	IOByteCount copied;
	uint32_t widthCopied;

	if ((self == nullptr) || (source == nullptr) || (length == 0u)) {
		return 0;
	}
	if (self->widthCaptureActive) {
		widthCopied = 0;
		if ((source != nullptr) &&
		    (offset < self->widthCaptureLimit)) {
			widthCopied = length;
			if (widthCopied >
			    (self->widthCaptureLimit - offset)) {
				widthCopied =
				    self->widthCaptureLimit - offset;
			}
			if (self->widthCaptureBuffer != nullptr) {
				memcpy(self->widthCaptureBuffer + offset,
				    source, widthCopied);
			}
		}
		self->widthCaptureCopied += widthCopied;
		return widthCopied;
	}

	if (self->qualCapture.active && (source != nullptr)) {
		const uint8_t *bytes = static_cast<const uint8_t *>(source);
		uint32_t index;

		for (index = 0; index < length; index++) {
			if (offset + index >=
			    sizeof(self->qualReference)) {
				if (self->qualCapture.mismatch_valid == 0) {
					self->qualCapture.mismatch_valid = 1;
					self->qualCapture.mismatch_offset =
					    offset + index;
				}
				break;
			}
			if (bytes[index] ==
			    self->qualReference[offset + index]) {
				self->qualCapture.matches++;
			} else if (self->qualCapture.mismatch_valid == 0) {
				self->qualCapture.mismatch_valid = 1;
				self->qualCapture.mismatch_offset =
				    offset + index;
			}
		}
		self->qualCapture.copied += length;
	}
	if (self->requestKernelBuffer != nullptr) {
		if ((offset >= self->requestKernelBytes) ||
		    (length > self->requestKernelBytes - offset)) {
			return 0;
		}
		memcpy(self->requestKernelBuffer + offset, source, length);
		return length;
	}
	if (self->requestBuffer == nullptr) {
		return 0;
	}
	copied = self->requestBuffer->writeBytes(offset, source, length);
	if (copied > 0xffffffffu) {
		return 0xffffffffu;
	}
	return (uint32_t)copied;
}

void
Gta4lEmmcBlock::copyContent(char *destination, const char *source) const
{
	uint32_t index = 0;

	if (destination == nullptr) {
		return;
	}
	if (source != nullptr) {
		while ((source[index] != 0) &&
		    (index + 1u < GTA4L_EMMC_BLOCK_CONTENT_BYTES)) {
			destination[index] = source[index];
			index++;
		}
	}
	destination[index] = 0;
}

bool
Gta4lEmmcBlock::ancestryContains(IOService *service) const
{
	IOService *provider;
	uint32_t depth;

	if (service == nullptr) {
		return false;
	}
	provider = service->getProvider();
	for (depth = 0; (depth < GTA4L_EMMC_BLOCK_ANCESTRY_DEPTH) &&
	    (provider != nullptr); depth++) {
		if (provider == this) {
			return true;
		}
		provider = provider->getProvider();
	}
	return false;
}

bool
Gta4lEmmcBlock::initializeHardware(void)
{
	int result;

	bzero(&platform, sizeof(platform));
	bzero(&host, sizeof(host));
	host.ops = &gta4l_emmc_block_platform_ops;
	host.context = &platform;
	host.counter_hz = gta4l_emmc_platform_counter_hz();
	host.fixed_1v8 = 1;
	host.pad_pwr_switch = 1;
	if (gta4l_emmc_platform_map(&platform) != 0) {
		return false;
	}
	result = gta4l_emmc_init(&host);
	if (result != GTA4L_EMMC_OK) {
		report.rc = (uint32_t)result;
		report.stop = 11;
		report.fail_valid = 1;
		report.fail_stage = host.last_step;
		report.fail_code = result;
		return false;
	}
	if (host.capacity_blocks == 0) {
		report.rc = (uint32_t)GTA4L_EMMC_ERR_ARG;
		report.stop = 11;
		report.fail_valid = 1;
		report.fail_stage = host.last_step;
		report.fail_code = GTA4L_EMMC_ERR_ARG;
		return false;
	}
	capacityBlocks = host.capacity_blocks;
	irqAttach();
	io.context = this;
	io.read_block = readBlockCallback;
	io.read_multi = (chunk != nullptr) ? readMultiCallback : nullptr;
	io.chunk_buffer = chunk;
	io.chunk_buffer_bytes = (chunk != nullptr) ?
	    GTA4L_EMMC_BLOCK_CHUNK_BYTES : 0u;
	io.copy_out = copyOutCallback;
	gta4l_emmc_block_init(&block, &io, capacityBlocks);
	return true;
}

/* Card init and every command stay polled. The interrupt is attached only
 * after the card is identified, and only the ADMA2 data loops use it, from a
 * context that may sleep; a refused attach leaves host.irq_enabled clear. */
void
Gta4lEmmcBlock::irqAttach(void)
{
	uint32_t value = 0u;
	uint32_t readback = 0u;
	uint64_t router = 0u;
	int rc;

	if (!PE_parse_boot_argn(GTA4L_EMMC_BLOCK_IRQ_ARG, &value,
	    sizeof(value)) || (value != 1u)) {
		return;
	}
	rc = gta4l_emmc_platform_irq_attach(&platform, &readback, &router);
	if (rc != 0) {
		IOLog("GTA4L-EMMC IRQ: attach intid=%u failed rc=0x%x; "
		    "polling\n", GTA4L_EMMC_PLATFORM_HC_INTID, (unsigned)rc);
		return;
	}
	host.irq_enabled = 1;
	irqMode = true;
	IOLog("GTA4L-EMMC IRQ: attached intid=%u gic=0x%x router=0x%llx "
	    "slice=%uus\n", GTA4L_EMMC_PLATFORM_HC_INTID, readback,
	    (unsigned long long)router, GTA4L_EMMC_IRQ_SLICE_US);
}

/* Counters are read without the gate; they are diagnostics only. */
void
Gta4lEmmcBlock::irqReport(bool periodic)
{
	uint64_t count = 0u;
	uint32_t normal = 0u;
	uint32_t error = 0u;

	if (!irqMode) {
		return;
	}
	if (!periodic) {
		if ((host.irq_enabled != 0) || irqOffLogged) {
			return;
		}
		irqOffLogged = true;
	}
	gta4l_emmc_platform_irq_stats(&count, &normal, &error);
	IOLog("GTA4L-EMMC IRQ: %s irq=%llu waits=%llu wakes=%llu "
	    "slices=%llu lost=%llu polled=%llu last=0x%04x/0x%04x\n",
	    (host.irq_enabled != 0) ? "on" : "off",
	    (unsigned long long)count,
	    (unsigned long long)host.irq_waits,
	    (unsigned long long)host.irq_wakes,
	    (unsigned long long)host.irq_timeouts,
	    (unsigned long long)host.irq_lost,
	    (unsigned long long)host.irq_polled, normal, error);
}

bool
Gta4lEmmcBlock::start(IOService *provider)
{
	const char *arguments = nullptr;
	uint32_t blockTokens;
	uint32_t probeTokens;
	uint32_t conflictTokens;
	uint32_t partobsTokens;
	uint32_t partcmpTokens;
	uint32_t partreadTokens;
	uint32_t deblockTokens;
	uint32_t breakupTokens;
	uint32_t sweepTokens;
	uint32_t consumeTokens;
	uint32_t widthTokens;
	uint32_t widthholdTokens;
	uint32_t widthpubTokens;
	uint32_t speedTokens;
	uint32_t bulkTokens;
	uint32_t dmaTokens;
	uint32_t liveTokens;
	uint32_t slowTokens;
	uint32_t windowsTokens;
	uint32_t verifyTokens;
	uint32_t rootTokens;
	uint32_t vreadTokens;
	uint32_t runcacheTokens;
	int value = 0;
	int partValue = 0;
	int partcmpValue = 0;
	int partreadValue = 0;
	int deblockValue = 0;
	int breakupValue = 0;
	int sweepValue = 0;
	int consumeValue = 0;
	int widthValue = 0;
	int widthholdValue = 0;
	int widthpubValue = 0;
	int speedValue = 0;
	int bulkValue = 0;
	int dmaValue = 0;
	int liveValue = 0;
	int slowValue = 0;
	int windowsValue = 0;
	int parsed;
	int partobsParsed;
	int partcmpParsed;
	int partreadParsed;
	int deblockParsed;
	int breakupParsed;
	int sweepParsed;
	int consumeParsed;
	int widthParsed;
	int widthholdParsed;
	int widthpubParsed;
	int speedParsed;
	int bulkParsed;
	int dmaParsed;
	int liveParsed;
	int slowParsed;
	int windowsParsed;
	int verifyValue = 0;
	int verifyParsed;
	int rootValue = 0;
	int rootParsed;
	int root;
	int vreadValue = 0;
	int vreadParsed;
	int vread;
	int runcacheValue = 0;
	int runcacheParsed;
	int runcache;
	int mode;
	int partobs;
	int partcmp;
	int partread;
	int deblock;
	int breakup;
	int sweep;
	int consume;
	int width;
	int widthhold;
	int widthpub;
	int speed;
	int bulk;
	int dma;
	int live;
	int slow;
	int windows;
	int baselineResult;

	if (windowRole) {
		return startWindow(provider);
	}
	arguments = PE_boot_args();
	blockTokens = gta4l_emmc_block_token_count(arguments,
	    GTA4L_EMMC_BLOCK_BOOT_ARG);
	probeTokens = gta4l_emmc_block_token_count(arguments,
	    GTA4L_EMMC_BLOCK_PROBE_ARG);
	partobsTokens = gta4l_emmc_block_token_count(arguments,
	    GTA4L_EMMC_BLOCK_PARTOBS_ARG);
	partcmpTokens = gta4l_emmc_block_token_count(arguments,
	    GTA4L_EMMC_BLOCK_PARTCMP_ARG);
	partreadTokens = gta4l_emmc_block_token_count(arguments,
	    GTA4L_EMMC_BLOCK_PARTREAD_ARG);
	deblockTokens = gta4l_emmc_block_token_count(arguments,
	    GTA4L_EMMC_BLOCK_DEBLOCK_ARG);
	breakupTokens = gta4l_emmc_block_token_count(arguments,
	    GTA4L_EMMC_BLOCK_BREAKUP_ARG);
	sweepTokens = gta4l_emmc_block_token_count(arguments,
	    GTA4L_EMMC_BLOCK_SWEEP_ARG);
	consumeTokens = gta4l_emmc_block_token_count(arguments,
	    GTA4L_EMMC_BLOCK_CONSUME_ARG);
	widthTokens = gta4l_emmc_block_token_count(arguments,
	    GTA4L_EMMC_BLOCK_WIDTH_ARG);
	widthholdTokens = gta4l_emmc_block_token_count(arguments,
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_ARG);
	widthpubTokens = gta4l_emmc_block_token_count(arguments,
	    GTA4L_EMMC_BLOCK_WIDTHPUB_ARG);
	speedTokens = gta4l_emmc_block_token_count(arguments,
	    GTA4L_EMMC_BLOCK_SPEED_ARG);
	bulkTokens = gta4l_emmc_block_token_count(arguments,
	    GTA4L_EMMC_BLOCK_BULK_ARG);
	dmaTokens = gta4l_emmc_block_token_count(arguments,
	    GTA4L_EMMC_BLOCK_DMA_ARG);
	liveTokens = gta4l_emmc_block_token_count(arguments,
	    GTA4L_EMMC_BLOCK_LIVE_ARG);
	slowTokens = gta4l_emmc_block_token_count(arguments,
	    GTA4L_EMMC_BLOCK_SLOW_ARG);
	windowsTokens = gta4l_emmc_block_token_count(arguments,
	    GTA4L_EMMC_BLOCK_WINDOWS_ARG);
	verifyTokens = gta4l_emmc_block_token_count(arguments,
	    GTA4L_EMMC_BLOCK_VERIFY_ARG);
	rootTokens = gta4l_emmc_block_token_count(arguments,
	    GTA4L_EMMC_BLOCK_ROOT_ARG);
	vreadTokens = gta4l_emmc_block_token_count(arguments,
	    GTA4L_EMMC_BLOCK_VREAD_ARG);
	runcacheTokens = gta4l_emmc_block_token_count(arguments,
	    GTA4L_EMMC_BLOCK_RUNCACHE_ARG);
	conflictTokens = gta4l_emmc_block_token_count(arguments,
	    "gta4l-sdhci-audit") +
	    gta4l_emmc_block_token_count(arguments, "gta4l-sdhci-snapshot") +
	    gta4l_emmc_block_token_count(arguments, "gta4l-sdhci-host-init") +
	    gta4l_emmc_block_token_count(arguments, "gta4l-emmc-mb");
	parsed = PE_parse_boot_argn(GTA4L_EMMC_BLOCK_BOOT_ARG, &value,
	    sizeof(value));
	if ((parsed == 0) && (blockTokens != 0)) {
		value = -1;
	}
	partobsParsed = PE_parse_boot_argn(GTA4L_EMMC_BLOCK_PARTOBS_ARG,
	    &partValue, sizeof(partValue));
	if ((partobsParsed == 0) && (partobsTokens != 0)) {
		partValue = -1;
	}
	partcmpParsed = PE_parse_boot_argn(GTA4L_EMMC_BLOCK_PARTCMP_ARG,
	    &partcmpValue, sizeof(partcmpValue));
	if ((partcmpParsed == 0) && (partcmpTokens != 0)) {
		partcmpValue = -1;
	}
	partreadParsed = PE_parse_boot_argn(GTA4L_EMMC_BLOCK_PARTREAD_ARG,
	    &partreadValue, sizeof(partreadValue));
	if ((partreadParsed == 0) && (partreadTokens != 0)) {
		partreadValue = -1;
	}
	deblockParsed = PE_parse_boot_argn(GTA4L_EMMC_BLOCK_DEBLOCK_ARG,
	    &deblockValue, sizeof(deblockValue));
	if ((deblockParsed == 0) && (deblockTokens != 0)) {
		deblockValue = -1;
	}
	breakupParsed = PE_parse_boot_argn(GTA4L_EMMC_BLOCK_BREAKUP_ARG,
	    &breakupValue, sizeof(breakupValue));
	if ((breakupParsed == 0) && (breakupTokens != 0)) {
		breakupValue = -1;
	}
	sweepParsed = PE_parse_boot_argn(GTA4L_EMMC_BLOCK_SWEEP_ARG,
	    &sweepValue, sizeof(sweepValue));
	if ((sweepParsed == 0) && (sweepTokens != 0)) {
		sweepValue = -1;
	}
	consumeParsed = PE_parse_boot_argn(GTA4L_EMMC_BLOCK_CONSUME_ARG,
	    &consumeValue, sizeof(consumeValue));
	if ((consumeParsed == 0) && (consumeTokens != 0)) {
		consumeValue = -1;
	}
	widthParsed = PE_parse_boot_argn(GTA4L_EMMC_BLOCK_WIDTH_ARG,
	    &widthValue, sizeof(widthValue));
	if ((widthParsed == 0) && (widthTokens != 0)) {
		widthValue = -1;
	}
	widthholdParsed = PE_parse_boot_argn(GTA4L_EMMC_BLOCK_WIDTHHOLD_ARG,
	    &widthholdValue, sizeof(widthholdValue));
	if ((widthholdParsed == 0) && (widthholdTokens != 0)) {
		widthholdValue = -1;
	}
	widthpubParsed = PE_parse_boot_argn(GTA4L_EMMC_BLOCK_WIDTHPUB_ARG,
	    &widthpubValue, sizeof(widthpubValue));
	if ((widthpubParsed == 0) && (widthpubTokens != 0)) {
		widthpubValue = -1;
	}
	speedParsed = PE_parse_boot_argn(GTA4L_EMMC_BLOCK_SPEED_ARG,
	    &speedValue, sizeof(speedValue));
	if ((speedParsed == 0) && (speedTokens != 0)) {
		speedValue = -1;
	}
	bulkParsed = PE_parse_boot_argn(GTA4L_EMMC_BLOCK_BULK_ARG,
	    &bulkValue, sizeof(bulkValue));
	if ((bulkParsed == 0) && (bulkTokens != 0)) {
		bulkValue = -1;
	}
	dmaParsed = PE_parse_boot_argn(GTA4L_EMMC_BLOCK_DMA_ARG,
	    &dmaValue, sizeof(dmaValue));
	if ((dmaParsed == 0) && (dmaTokens != 0)) {
		dmaValue = -1;
	}
	liveParsed = PE_parse_boot_argn(GTA4L_EMMC_BLOCK_LIVE_ARG,
	    &liveValue, sizeof(liveValue));
	if ((liveParsed == 0) && (liveTokens != 0)) {
		liveValue = -1;
	}
	slowParsed = PE_parse_boot_argn(GTA4L_EMMC_BLOCK_SLOW_ARG,
	    &slowValue, sizeof(slowValue));
	if ((slowParsed == 0) && (slowTokens != 0)) {
		slowValue = -1;
	}
	windowsParsed = PE_parse_boot_argn(GTA4L_EMMC_BLOCK_WINDOWS_ARG,
	    &windowsValue, sizeof(windowsValue));
	if ((windowsParsed == 0) && (windowsTokens != 0)) {
		windowsValue = -1;
	}
	verifyParsed = PE_parse_boot_argn(GTA4L_EMMC_BLOCK_VERIFY_ARG,
	    &verifyValue, sizeof(verifyValue));
	if ((verifyParsed == 0) && (verifyTokens != 0)) {
		verifyValue = -1;
	}
	rootParsed = PE_parse_boot_argn(GTA4L_EMMC_BLOCK_ROOT_ARG,
	    &rootValue, sizeof(rootValue));
	if ((rootParsed == 0) && (rootTokens != 0)) {
		rootValue = -1;
	}
	vreadParsed = PE_parse_boot_argn(GTA4L_EMMC_BLOCK_VREAD_ARG,
	    &vreadValue, sizeof(vreadValue));
	if ((vreadParsed == 0) && (vreadTokens != 0)) {
		vreadValue = -1;
	}
	runcacheParsed = PE_parse_boot_argn(GTA4L_EMMC_BLOCK_RUNCACHE_ARG,
	    &runcacheValue, sizeof(runcacheValue));
	if ((runcacheParsed == 0) && (runcacheTokens != 0)) {
		runcacheValue = -1;
	}
#ifndef GTA4L_EMMC_BLOCK_HOST_TEST
	/* The normal boot no longer spells out the verified-root preset in boot
	 * arguments; an explicit gta4l-emmc-block token still selects any
	 * diagnostic rung or 0 disables the driver. */
	if ((blockTokens == 0) && (probeTokens == 0) &&
	    (conflictTokens == 0) && (partobsTokens == 0) &&
	    (partcmpTokens == 0) && (partreadTokens == 0) &&
	    (deblockTokens == 0) && (breakupTokens == 0) &&
	    (sweepTokens == 0) && (consumeTokens == 0) &&
	    (widthTokens == 0) && (widthholdTokens == 0) &&
	    (widthpubTokens == 0) && (speedTokens == 0) &&
	    (bulkTokens == 0) && (dmaTokens == 0) &&
	    (liveTokens == 0) && (slowTokens == 0) &&
	    (windowsTokens == 0) && (verifyTokens == 0) &&
	    (rootTokens == 0) && (vreadTokens == 0) &&
	    (runcacheTokens == 0)) {
		blockTokens = 1;
		value = GTA4L_EMMC_BLOCK_MODE_REPORT_CHUNKED;
		parsed = 1;
		windowsTokens = 1;
		windowsValue = 1;
		windowsParsed = 1;
		verifyTokens = 1;
		verifyValue = 1;
		verifyParsed = 1;
		dmaTokens = 1;
		dmaValue = GTA4L_EMMC_BLOCK_DMA_ON;
		dmaParsed = 1;
		rootTokens = 1;
		rootValue = GTA4L_EMMC_BLOCK_ROOT_ON;
		rootParsed = 1;
	}
#endif
	mode = gta4l_emmc_block_mode_select(blockTokens != 0, value,
	    probeTokens != 0, conflictTokens != 0, blockTokens > 1u);
	if (mode == GTA4L_EMMC_BLOCK_SELECT_INERT) {
		if (partobsTokens != 0) {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-partobs requires "
			    "gta4l-emmc-block=1 or 3\n");
		}
		if (partcmpTokens != 0) {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-partcmp requires "
			    "gta4l-emmc-block=1 or 3\n");
		}
		if (windowsTokens != 0) {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-windows requires "
			    "gta4l-emmc-block=3\n");
		}
		if (partreadTokens != 0) {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-partread requires "
			    "gta4l-emmc-block=1 or 3\n");
		}
		if (deblockTokens != 0) {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-deblock requires "
			    "gta4l-emmc-block=1 or 3\n");
		}
		if (breakupTokens != 0) {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-breakup requires "
			    "gta4l-emmc-block=1 or 3\n");
		}
		if (sweepTokens != 0) {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-sweep requires "
			    "gta4l-emmc-block=1 or 3\n");
		}
		if (consumeTokens != 0) {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-consume requires "
			    "gta4l-emmc-block=3\n");
		}
		if (widthTokens != 0) {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-width requires "
			    "gta4l-emmc-block=3\n");
		}
		if (widthholdTokens != 0) {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-widthhold requires "
			    "gta4l-emmc-block=3\n");
		}
		if (widthpubTokens != 0) {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-widthpub requires "
			    "gta4l-emmc-block=3\n");
		}
		if (speedTokens != 0) {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-speed requires "
			    "gta4l-emmc-block=3\n");
		}
		if (bulkTokens != 0) {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-bulk requires "
			    "gta4l-emmc-block=3\n");
		}
		if (liveTokens != 0) {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-live requires "
			    "gta4l-emmc-block=3\n");
		}
		if (slowTokens != 0) {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-slow requires "
			    "gta4l-emmc-live=1\n");
		}
		return false;
	}
	if ((mode != GTA4L_EMMC_BLOCK_SELECT_REPORT) &&
	    (mode != GTA4L_EMMC_BLOCK_SELECT_REPORT_CHUNKED)) {
		if (blockTokens > 1u) {
			IOLog("GTA4L-EMMC P5 REFUSED: duplicate "
			    "gta4l-emmc-block token\n");
		} else if (probeTokens != 0) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-probe "
			    "selected\n");
		} else if (conflictTokens != 0) {
			IOLog("GTA4L-EMMC P5 REFUSED: another SDHCI "
			    "diagnostic selected\n");
		} else if (value == GTA4L_EMMC_BLOCK_MODE_PUBLISH) {
			IOLog("GTA4L-EMMC P5 REFUSED: publish-only mode 2 "
			    "is deferred\n");
		} else {
			IOLog("GTA4L-EMMC P5 REFUSED: malformed "
			    "gta4l-emmc-block value\n");
		}
		return false;
	}
	partobs = gta4l_emmc_block_partobs_select(partobsTokens != 0,
	    partValue, partobsTokens > 1u, 1, speedTokens != 0);
	if (partobs == GTA4L_EMMC_BLOCK_PARTOBS_REFUSED) {
		if (partobsTokens > 1u) {
			IOLog("GTA4L-EMMC P5 REFUSED: duplicate "
			    "gta4l-emmc-partobs token\n");
		} else if (speedTokens != 0) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partobs "
			    "and gta4l-emmc-speed are mutually "
			    "exclusive\n");
		} else {
			IOLog("GTA4L-EMMC P5 REFUSED: malformed "
			    "gta4l-emmc-partobs value\n");
		}
		return false;
	}
	partObsMode = (partobs == GTA4L_EMMC_BLOCK_PARTOBS_ON);
	partcmp = gta4l_emmc_block_partcmp_select(partcmpTokens != 0,
	    partcmpValue, partcmpTokens > 1u, 1,
	    partobs == GTA4L_EMMC_BLOCK_PARTOBS_ON, speedTokens != 0);
	if (partcmp == GTA4L_EMMC_BLOCK_PARTCMP_REFUSED) {
		if (partcmpTokens > 1u) {
			IOLog("GTA4L-EMMC P5 REFUSED: duplicate "
			    "gta4l-emmc-partcmp token\n");
		} else if (partobs == GTA4L_EMMC_BLOCK_PARTOBS_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partobs "
			    "and gta4l-emmc-partcmp are mutually "
			    "exclusive\n");
		} else if (speedTokens != 0) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partcmp "
			    "and gta4l-emmc-speed are mutually "
			    "exclusive\n");
		} else {
			IOLog("GTA4L-EMMC P5 REFUSED: malformed "
			    "gta4l-emmc-partcmp value\n");
		}
		return false;
	}
	partCmpMode = (partcmp == GTA4L_EMMC_BLOCK_PARTCMP_ON);
	partread = gta4l_emmc_block_partread_select(partreadTokens != 0,
	    partreadValue, partreadTokens > 1u, 1,
	    partobs == GTA4L_EMMC_BLOCK_PARTOBS_ON,
	    partcmp == GTA4L_EMMC_BLOCK_PARTCMP_ON,
	    speedTokens != 0);
	if (partread == GTA4L_EMMC_BLOCK_PARTREAD_REFUSED) {
		if (partreadTokens > 1u) {
			IOLog("GTA4L-EMMC P5 REFUSED: duplicate "
			    "gta4l-emmc-partread token\n");
		} else if (partobs == GTA4L_EMMC_BLOCK_PARTOBS_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partobs "
			    "and gta4l-emmc-partread are mutually "
			    "exclusive\n");
		} else if (partcmp == GTA4L_EMMC_BLOCK_PARTCMP_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partcmp "
			    "and gta4l-emmc-partread are mutually "
			    "exclusive\n");
		} else if (speedTokens != 0) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partread "
			    "and gta4l-emmc-speed are mutually "
			    "exclusive\n");
		} else {
			IOLog("GTA4L-EMMC P5 REFUSED: malformed "
			    "gta4l-emmc-partread value\n");
		}
		return false;
	}
	partReadMode = (partread == GTA4L_EMMC_BLOCK_PARTREAD_ON);
	deblock = gta4l_emmc_block_deblock_select(deblockTokens != 0,
	    deblockValue, deblockTokens > 1u, 1,
	    partobs == GTA4L_EMMC_BLOCK_PARTOBS_ON,
	    partcmp == GTA4L_EMMC_BLOCK_PARTCMP_ON,
	    partread == GTA4L_EMMC_BLOCK_PARTREAD_ON,
	    speedTokens != 0);
	if (deblock == GTA4L_EMMC_BLOCK_DEBLOCK_REFUSED) {
		if (deblockTokens > 1u) {
			IOLog("GTA4L-EMMC P5 REFUSED: duplicate "
			    "gta4l-emmc-deblock token\n");
		} else if (partobs == GTA4L_EMMC_BLOCK_PARTOBS_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partobs "
			    "and gta4l-emmc-deblock are mutually "
			    "exclusive\n");
		} else if (partcmp == GTA4L_EMMC_BLOCK_PARTCMP_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partcmp "
			    "and gta4l-emmc-deblock are mutually "
			    "exclusive\n");
		} else if (partread == GTA4L_EMMC_BLOCK_PARTREAD_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partread "
			    "and gta4l-emmc-deblock are mutually "
			    "exclusive\n");
		} else if (speedTokens != 0) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-deblock "
			    "and gta4l-emmc-speed are mutually "
			    "exclusive\n");
		} else {
			IOLog("GTA4L-EMMC P5 REFUSED: malformed "
			    "gta4l-emmc-deblock value\n");
		}
		return false;
	}
	deblockMode = (deblock == GTA4L_EMMC_BLOCK_DEBLOCK_ON);
	breakup = gta4l_emmc_block_breakup_select(breakupTokens != 0,
	    breakupValue, breakupTokens > 1u, 1,
	    partobs == GTA4L_EMMC_BLOCK_PARTOBS_ON,
	    partcmp == GTA4L_EMMC_BLOCK_PARTCMP_ON,
	    partread == GTA4L_EMMC_BLOCK_PARTREAD_ON,
	    deblock == GTA4L_EMMC_BLOCK_DEBLOCK_ON, speedTokens != 0);
	if (breakup == GTA4L_EMMC_BLOCK_BREAKUP_REFUSED) {
		if (breakupTokens > 1u) {
			IOLog("GTA4L-EMMC P5 REFUSED: duplicate "
			    "gta4l-emmc-breakup token\n");
		} else if (partobs == GTA4L_EMMC_BLOCK_PARTOBS_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partobs "
			    "and gta4l-emmc-breakup are mutually "
			    "exclusive\n");
		} else if (partcmp == GTA4L_EMMC_BLOCK_PARTCMP_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partcmp "
			    "and gta4l-emmc-breakup are mutually "
			    "exclusive\n");
		} else if (partread == GTA4L_EMMC_BLOCK_PARTREAD_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partread "
			    "and gta4l-emmc-breakup are mutually "
			    "exclusive\n");
		} else if (deblock == GTA4L_EMMC_BLOCK_DEBLOCK_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-deblock "
			    "and gta4l-emmc-breakup are mutually "
			    "exclusive\n");
		} else if (speedTokens != 0) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-breakup "
			    "and gta4l-emmc-speed are mutually "
			    "exclusive\n");
		} else {
			IOLog("GTA4L-EMMC P5 REFUSED: malformed "
			    "gta4l-emmc-breakup value\n");
		}
		return false;
	}
	breakupMode = (breakup == GTA4L_EMMC_BLOCK_BREAKUP_ON);
	sweep = gta4l_emmc_block_sweep_select(sweepTokens != 0, sweepValue,
	    sweepTokens > 1u, 1,
	    partobs == GTA4L_EMMC_BLOCK_PARTOBS_ON,
	    partcmp == GTA4L_EMMC_BLOCK_PARTCMP_ON,
	    partread == GTA4L_EMMC_BLOCK_PARTREAD_ON,
	    deblock == GTA4L_EMMC_BLOCK_DEBLOCK_ON,
	    breakup == GTA4L_EMMC_BLOCK_BREAKUP_ON, speedTokens != 0);
	if (sweep == GTA4L_EMMC_BLOCK_SWEEP_REFUSED) {
		if (sweepTokens > 1u) {
			IOLog("GTA4L-EMMC P5 REFUSED: duplicate "
			    "gta4l-emmc-sweep token\n");
		} else if (partobs == GTA4L_EMMC_BLOCK_PARTOBS_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partobs "
			    "and gta4l-emmc-sweep are mutually "
			    "exclusive\n");
		} else if (partcmp == GTA4L_EMMC_BLOCK_PARTCMP_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partcmp "
			    "and gta4l-emmc-sweep are mutually "
			    "exclusive\n");
		} else if (partread == GTA4L_EMMC_BLOCK_PARTREAD_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partread "
			    "and gta4l-emmc-sweep are mutually "
			    "exclusive\n");
		} else if (deblock == GTA4L_EMMC_BLOCK_DEBLOCK_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-deblock "
			    "and gta4l-emmc-sweep are mutually "
			    "exclusive\n");
		} else if (breakup == GTA4L_EMMC_BLOCK_BREAKUP_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-breakup "
			    "and gta4l-emmc-sweep are mutually "
			    "exclusive\n");
		} else if (speedTokens != 0) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-sweep "
			    "and gta4l-emmc-speed are mutually "
			    "exclusive\n");
		} else {
			IOLog("GTA4L-EMMC P5 REFUSED: malformed "
			    "gta4l-emmc-sweep value\n");
		}
		return false;
	}
	sweepMode = (sweep == GTA4L_EMMC_BLOCK_SWEEP_ON);
	consume = gta4l_emmc_block_consume_select(consumeTokens != 0,
	    consumeValue, consumeTokens > 1u, 1, value,
	    partobs == GTA4L_EMMC_BLOCK_PARTOBS_ON,
	    partcmp == GTA4L_EMMC_BLOCK_PARTCMP_ON,
	    partread == GTA4L_EMMC_BLOCK_PARTREAD_ON,
	    deblock == GTA4L_EMMC_BLOCK_DEBLOCK_ON,
	    breakup == GTA4L_EMMC_BLOCK_BREAKUP_ON,
	    sweep == GTA4L_EMMC_BLOCK_SWEEP_ON, speedTokens != 0);
	if (consume == GTA4L_EMMC_BLOCK_CONSUME_REFUSED) {
		if (consumeTokens > 1u) {
			IOLog("GTA4L-EMMC P5 REFUSED: duplicate "
			    "gta4l-emmc-consume token\n");
		} else if (value != GTA4L_EMMC_BLOCK_MODE_REPORT_CHUNKED) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-consume "
			    "requires gta4l-emmc-block=3\n");
		} else if (partobs == GTA4L_EMMC_BLOCK_PARTOBS_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partobs "
			    "and gta4l-emmc-consume are mutually "
			    "exclusive\n");
		} else if (partcmp == GTA4L_EMMC_BLOCK_PARTCMP_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partcmp "
			    "and gta4l-emmc-consume are mutually "
			    "exclusive\n");
		} else if (partread == GTA4L_EMMC_BLOCK_PARTREAD_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partread "
			    "and gta4l-emmc-consume are mutually "
			    "exclusive\n");
		} else if (deblock == GTA4L_EMMC_BLOCK_DEBLOCK_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-deblock "
			    "and gta4l-emmc-consume are mutually "
			    "exclusive\n");
		} else if (breakup == GTA4L_EMMC_BLOCK_BREAKUP_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-breakup "
			    "and gta4l-emmc-consume are mutually "
			    "exclusive\n");
		} else if (sweep == GTA4L_EMMC_BLOCK_SWEEP_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-sweep "
			    "and gta4l-emmc-consume are mutually "
			    "exclusive\n");
		} else if (speedTokens != 0) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-consume "
			    "and gta4l-emmc-speed are mutually "
			    "exclusive\n");
		} else {
			IOLog("GTA4L-EMMC P5 REFUSED: malformed "
			    "gta4l-emmc-consume value\n");
		}
		return false;
	}
	consumeMode = (consume == GTA4L_EMMC_BLOCK_CONSUME_ON);
	width = gta4l_emmc_block_width_select(widthTokens != 0, widthValue,
	    widthTokens > 1u, 1, value,
	    partobs == GTA4L_EMMC_BLOCK_PARTOBS_ON,
	    partcmp == GTA4L_EMMC_BLOCK_PARTCMP_ON,
	    partread == GTA4L_EMMC_BLOCK_PARTREAD_ON,
	    deblock == GTA4L_EMMC_BLOCK_DEBLOCK_ON,
	    breakup == GTA4L_EMMC_BLOCK_BREAKUP_ON,
	    sweep == GTA4L_EMMC_BLOCK_SWEEP_ON,
	    consume == GTA4L_EMMC_BLOCK_CONSUME_ON, speedTokens != 0);
	if (width == GTA4L_EMMC_BLOCK_WIDTH_REFUSED) {
		if (widthTokens > 1u) {
			IOLog("GTA4L-EMMC P5 REFUSED: duplicate "
			    "gta4l-emmc-width token\n");
		} else if (value != GTA4L_EMMC_BLOCK_MODE_REPORT_CHUNKED) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-width "
			    "requires gta4l-emmc-block=3\n");
		} else if (partobs == GTA4L_EMMC_BLOCK_PARTOBS_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partobs "
			    "and gta4l-emmc-width are mutually "
			    "exclusive\n");
		} else if (partcmp == GTA4L_EMMC_BLOCK_PARTCMP_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partcmp "
			    "and gta4l-emmc-width are mutually "
			    "exclusive\n");
		} else if (partread == GTA4L_EMMC_BLOCK_PARTREAD_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partread "
			    "and gta4l-emmc-width are mutually "
			    "exclusive\n");
		} else if (deblock == GTA4L_EMMC_BLOCK_DEBLOCK_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-deblock "
			    "and gta4l-emmc-width are mutually "
			    "exclusive\n");
		} else if (breakup == GTA4L_EMMC_BLOCK_BREAKUP_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-breakup "
			    "and gta4l-emmc-width are mutually "
			    "exclusive\n");
		} else if (sweep == GTA4L_EMMC_BLOCK_SWEEP_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-sweep "
			    "and gta4l-emmc-width are mutually "
			    "exclusive\n");
		} else if (consume == GTA4L_EMMC_BLOCK_CONSUME_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-consume "
			    "and gta4l-emmc-width are mutually "
			    "exclusive\n");
		} else if (speedTokens != 0) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-width "
			    "and gta4l-emmc-speed are mutually "
			    "exclusive\n");
		} else {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-width "
			    "value must be 4; 1-bit is the absence of the "
			    "token\n");
		}
		return false;
	}
	widthMode = (width == GTA4L_EMMC_BLOCK_WIDTH_ON);
	widthhold = gta4l_emmc_block_widthhold_select(
	    widthholdTokens != 0, widthholdValue, widthholdTokens > 1u,
	    1, value,
	    partobs == GTA4L_EMMC_BLOCK_PARTOBS_ON,
	    partcmp == GTA4L_EMMC_BLOCK_PARTCMP_ON,
	    partread == GTA4L_EMMC_BLOCK_PARTREAD_ON,
	    deblock == GTA4L_EMMC_BLOCK_DEBLOCK_ON,
	    breakup == GTA4L_EMMC_BLOCK_BREAKUP_ON,
	    sweep == GTA4L_EMMC_BLOCK_SWEEP_ON,
	    consume == GTA4L_EMMC_BLOCK_CONSUME_ON,
	    width == GTA4L_EMMC_BLOCK_WIDTH_ON, speedTokens != 0);
	if (widthhold == GTA4L_EMMC_BLOCK_WIDTHHOLD_REFUSED) {
		if (widthholdTokens > 1u) {
			IOLog("GTA4L-EMMC P5 REFUSED: duplicate "
			    "gta4l-emmc-widthhold token\n");
		} else if (value != GTA4L_EMMC_BLOCK_MODE_REPORT_CHUNKED) {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-widthhold requires "
			    "gta4l-emmc-block=3\n");
		} else if (partobs == GTA4L_EMMC_BLOCK_PARTOBS_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partobs "
			    "and gta4l-emmc-widthhold are mutually "
			    "exclusive\n");
		} else if (partcmp == GTA4L_EMMC_BLOCK_PARTCMP_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partcmp "
			    "and gta4l-emmc-widthhold are mutually "
			    "exclusive\n");
		} else if (partread == GTA4L_EMMC_BLOCK_PARTREAD_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partread "
			    "and gta4l-emmc-widthhold are mutually "
			    "exclusive\n");
		} else if (deblock == GTA4L_EMMC_BLOCK_DEBLOCK_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-deblock "
			    "and gta4l-emmc-widthhold are mutually "
			    "exclusive\n");
		} else if (breakup == GTA4L_EMMC_BLOCK_BREAKUP_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-breakup "
			    "and gta4l-emmc-widthhold are mutually "
			    "exclusive\n");
		} else if (sweep == GTA4L_EMMC_BLOCK_SWEEP_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-sweep "
			    "and gta4l-emmc-widthhold are mutually "
			    "exclusive\n");
		} else if (consume == GTA4L_EMMC_BLOCK_CONSUME_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-consume "
			    "and gta4l-emmc-widthhold are mutually "
			    "exclusive\n");
		} else if (width == GTA4L_EMMC_BLOCK_WIDTH_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-width "
			    "and gta4l-emmc-widthhold are mutually "
			    "exclusive\n");
		} else if (speedTokens != 0) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-widthhold "
			    "and gta4l-emmc-speed are mutually "
			    "exclusive\n");
		} else {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-widthhold value must be 1; "
			    "1-bit is the absence of the token\n");
		}
		return false;
	}
	widthholdMode =
	    (widthhold == GTA4L_EMMC_BLOCK_WIDTHHOLD_ON);
	widthpub = gta4l_emmc_block_widthpub_select(
	    widthpubTokens != 0, widthpubValue, widthpubTokens > 1u,
	    1, value,
	    partobs == GTA4L_EMMC_BLOCK_PARTOBS_ON,
	    partcmp == GTA4L_EMMC_BLOCK_PARTCMP_ON,
	    partread == GTA4L_EMMC_BLOCK_PARTREAD_ON,
	    deblock == GTA4L_EMMC_BLOCK_DEBLOCK_ON,
	    breakup == GTA4L_EMMC_BLOCK_BREAKUP_ON,
	    sweep == GTA4L_EMMC_BLOCK_SWEEP_ON,
	    consume == GTA4L_EMMC_BLOCK_CONSUME_ON,
	    width == GTA4L_EMMC_BLOCK_WIDTH_ON,
	    widthhold == GTA4L_EMMC_BLOCK_WIDTHHOLD_ON,
	    speedTokens != 0);
	if (widthpub == GTA4L_EMMC_BLOCK_WIDTHPUB_REFUSED) {
		if (widthpubTokens > 1u) {
			IOLog("GTA4L-EMMC P5 REFUSED: duplicate "
			    "gta4l-emmc-widthpub token\n");
		} else if (value != GTA4L_EMMC_BLOCK_MODE_REPORT_CHUNKED) {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-widthpub requires "
			    "gta4l-emmc-block=3\n");
		} else if (partobs == GTA4L_EMMC_BLOCK_PARTOBS_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partobs "
			    "and gta4l-emmc-widthpub are mutually "
			    "exclusive\n");
		} else if (partcmp == GTA4L_EMMC_BLOCK_PARTCMP_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partcmp "
			    "and gta4l-emmc-widthpub are mutually "
			    "exclusive\n");
		} else if (partread == GTA4L_EMMC_BLOCK_PARTREAD_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partread "
			    "and gta4l-emmc-widthpub are mutually "
			    "exclusive\n");
		} else if (deblock == GTA4L_EMMC_BLOCK_DEBLOCK_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-deblock "
			    "and gta4l-emmc-widthpub are mutually "
			    "exclusive\n");
		} else if (breakup == GTA4L_EMMC_BLOCK_BREAKUP_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-breakup "
			    "and gta4l-emmc-widthpub are mutually "
			    "exclusive\n");
		} else if (sweep == GTA4L_EMMC_BLOCK_SWEEP_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-sweep "
			    "and gta4l-emmc-widthpub are mutually "
			    "exclusive\n");
		} else if (consume == GTA4L_EMMC_BLOCK_CONSUME_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-consume "
			    "and gta4l-emmc-widthpub are mutually "
			    "exclusive\n");
		} else if (width == GTA4L_EMMC_BLOCK_WIDTH_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-width "
			    "and gta4l-emmc-widthpub are mutually "
			    "exclusive\n");
		} else if (widthhold == GTA4L_EMMC_BLOCK_WIDTHHOLD_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-widthhold and "
			    "gta4l-emmc-widthpub are mutually "
			    "exclusive\n");
		} else if (speedTokens != 0) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-widthpub "
			    "and gta4l-emmc-speed are mutually "
			    "exclusive\n");
		} else {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-widthpub value must be 1; "
			    "1-bit is the absence of the token\n");
		}
		return false;
	}
	widthpubMode =
	    (widthpub == GTA4L_EMMC_BLOCK_WIDTHPUB_ON);

	speed = gta4l_emmc_block_speed_select(
	    speedTokens != 0, speedValue, speedTokens > 1u,
	    1, value,
	    partobs == GTA4L_EMMC_BLOCK_PARTOBS_ON,
	    partcmp == GTA4L_EMMC_BLOCK_PARTCMP_ON,
	    partread == GTA4L_EMMC_BLOCK_PARTREAD_ON,
	    deblock == GTA4L_EMMC_BLOCK_DEBLOCK_ON,
	    breakup == GTA4L_EMMC_BLOCK_BREAKUP_ON,
	    sweep == GTA4L_EMMC_BLOCK_SWEEP_ON,
	    consume == GTA4L_EMMC_BLOCK_CONSUME_ON,
	    width == GTA4L_EMMC_BLOCK_WIDTH_ON,
	    widthhold == GTA4L_EMMC_BLOCK_WIDTHHOLD_ON,
	    widthpub == GTA4L_EMMC_BLOCK_WIDTHPUB_ON);
	if (speed == GTA4L_EMMC_BLOCK_SPEED_REFUSED) {
		if (speedTokens > 1u) {
			IOLog("GTA4L-EMMC P5 REFUSED: duplicate "
			    "gta4l-emmc-speed token\n");
		} else if (value != GTA4L_EMMC_BLOCK_MODE_REPORT_CHUNKED) {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-speed requires "
			    "gta4l-emmc-block=3\n");
		} else if (partobs == GTA4L_EMMC_BLOCK_PARTOBS_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partobs "
			    "and gta4l-emmc-speed are mutually "
			    "exclusive\n");
		} else if (partcmp == GTA4L_EMMC_BLOCK_PARTCMP_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partcmp "
			    "and gta4l-emmc-speed are mutually "
			    "exclusive\n");
		} else if (partread == GTA4L_EMMC_BLOCK_PARTREAD_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partread "
			    "and gta4l-emmc-speed are mutually "
			    "exclusive\n");
		} else if (deblock == GTA4L_EMMC_BLOCK_DEBLOCK_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-deblock "
			    "and gta4l-emmc-speed are mutually "
			    "exclusive\n");
		} else if (breakup == GTA4L_EMMC_BLOCK_BREAKUP_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-breakup "
			    "and gta4l-emmc-speed are mutually "
			    "exclusive\n");
		} else if (sweep == GTA4L_EMMC_BLOCK_SWEEP_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-sweep "
			    "and gta4l-emmc-speed are mutually "
			    "exclusive\n");
		} else if (consume == GTA4L_EMMC_BLOCK_CONSUME_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-consume "
			    "and gta4l-emmc-speed are mutually "
			    "exclusive\n");
		} else if (width == GTA4L_EMMC_BLOCK_WIDTH_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-width "
			    "and gta4l-emmc-speed are mutually "
			    "exclusive\n");
		} else if (widthhold == GTA4L_EMMC_BLOCK_WIDTHHOLD_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-widthhold and "
			    "gta4l-emmc-speed are mutually "
			    "exclusive\n");
		} else if (widthpub == GTA4L_EMMC_BLOCK_WIDTHPUB_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-widthpub and "
			    "gta4l-emmc-speed are mutually "
			    "exclusive\n");
		} else {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-speed value must be 1; "
			    "absence selects the normal 400 kHz path\n");
		}
		return false;
	}
	speedMode = (speed == GTA4L_EMMC_BLOCK_SPEED_ON);
	bulk = gta4l_emmc_block_bulk_select(
	    bulkTokens != 0, bulkValue, bulkTokens > 1u,
	    1, value,
	    partobs == GTA4L_EMMC_BLOCK_PARTOBS_ON,
	    partcmp == GTA4L_EMMC_BLOCK_PARTCMP_ON,
	    partread == GTA4L_EMMC_BLOCK_PARTREAD_ON,
	    deblock == GTA4L_EMMC_BLOCK_DEBLOCK_ON,
	    breakup == GTA4L_EMMC_BLOCK_BREAKUP_ON,
	    sweep == GTA4L_EMMC_BLOCK_SWEEP_ON,
	    consume == GTA4L_EMMC_BLOCK_CONSUME_ON,
	    width == GTA4L_EMMC_BLOCK_WIDTH_ON,
	    widthhold == GTA4L_EMMC_BLOCK_WIDTHHOLD_ON,
	    widthpub == GTA4L_EMMC_BLOCK_WIDTHPUB_ON,
	    speed == GTA4L_EMMC_BLOCK_SPEED_ON);
	if (bulk == GTA4L_EMMC_BLOCK_BULK_REFUSED) {
		if (bulkTokens > 1u) {
			IOLog("GTA4L-EMMC P5 REFUSED: duplicate "
			    "gta4l-emmc-bulk token\n");
		} else if (value != GTA4L_EMMC_BLOCK_MODE_REPORT_CHUNKED) {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-bulk requires "
			    "gta4l-emmc-block=3\n");
		} else if (partobs == GTA4L_EMMC_BLOCK_PARTOBS_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partobs "
			    "and gta4l-emmc-bulk are mutually "
			    "exclusive\n");
		} else if (partcmp == GTA4L_EMMC_BLOCK_PARTCMP_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partcmp "
			    "and gta4l-emmc-bulk are mutually "
			    "exclusive\n");
		} else if (partread == GTA4L_EMMC_BLOCK_PARTREAD_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-partread "
			    "and gta4l-emmc-bulk are mutually "
			    "exclusive\n");
		} else if (deblock == GTA4L_EMMC_BLOCK_DEBLOCK_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-deblock "
			    "and gta4l-emmc-bulk are mutually "
			    "exclusive\n");
		} else if (breakup == GTA4L_EMMC_BLOCK_BREAKUP_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-breakup "
			    "and gta4l-emmc-bulk are mutually "
			    "exclusive\n");
		} else if (sweep == GTA4L_EMMC_BLOCK_SWEEP_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-sweep "
			    "and gta4l-emmc-bulk are mutually "
			    "exclusive\n");
		} else if (consume == GTA4L_EMMC_BLOCK_CONSUME_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-consume "
			    "and gta4l-emmc-bulk are mutually "
			    "exclusive\n");
		} else if (width == GTA4L_EMMC_BLOCK_WIDTH_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-width "
			    "and gta4l-emmc-bulk are mutually "
			    "exclusive\n");
		} else if (widthhold == GTA4L_EMMC_BLOCK_WIDTHHOLD_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-widthhold and "
			    "gta4l-emmc-bulk are mutually "
			    "exclusive\n");
		} else if (widthpub == GTA4L_EMMC_BLOCK_WIDTHPUB_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-widthpub and "
			    "gta4l-emmc-bulk are mutually "
			    "exclusive\n");
		} else if (speed == GTA4L_EMMC_BLOCK_SPEED_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-speed and "
			    "gta4l-emmc-bulk are mutually "
			    "exclusive\n");
		} else {
			IOLog("GTA4L-EMMC P5 REFUSED: "
			    "gta4l-emmc-bulk value must be 1; "
			    "absence selects the normal 400 kHz path\n");
		}
		return false;
	}
	bulkMode = (bulk == GTA4L_EMMC_BLOCK_BULK_ON);
	dma = gta4l_emmc_block_dma_select(
	    dmaTokens != 0, dmaValue, dmaTokens > 1u,
	    1, value,
	    bulk == GTA4L_EMMC_BLOCK_BULK_ON,
	    windowsTokens != 0u,
	    partobs == GTA4L_EMMC_BLOCK_PARTOBS_ON,
	    partcmp == GTA4L_EMMC_BLOCK_PARTCMP_ON,
	    partread == GTA4L_EMMC_BLOCK_PARTREAD_ON,
	    deblock == GTA4L_EMMC_BLOCK_DEBLOCK_ON,
	    breakup == GTA4L_EMMC_BLOCK_BREAKUP_ON,
	    sweep == GTA4L_EMMC_BLOCK_SWEEP_ON,
	    consume == GTA4L_EMMC_BLOCK_CONSUME_ON,
	    width == GTA4L_EMMC_BLOCK_WIDTH_ON,
	    widthhold == GTA4L_EMMC_BLOCK_WIDTHHOLD_ON,
	    widthpub == GTA4L_EMMC_BLOCK_WIDTHPUB_ON,
	    speed == GTA4L_EMMC_BLOCK_SPEED_ON);
	if (dma == GTA4L_EMMC_BLOCK_DMA_REFUSED) {
		if (dmaTokens > 1u) {
			IOLog("GTA4L-EMMC P5 REFUSED: duplicate "
			    "gta4l-emmc-dma token\n");
		} else if (value != GTA4L_EMMC_BLOCK_MODE_REPORT_CHUNKED) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-dma "
			    "requires gta4l-emmc-block=3\n");
		} else if ((bulk != GTA4L_EMMC_BLOCK_BULK_ON) &&
		    (windowsTokens == 0u)) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-dma "
			    "requires gta4l-emmc-bulk=1 or "
			    "gta4l-emmc-windows=1\n");
		} else if (dmaValue != (int)GTA4L_EMMC_BLOCK_DMA_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-dma "
			    "value must be 1\n");
		} else {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-dma "
			    "conflicts with another diagnostic selector\n");
		}
		return false;
	}
	dmaMode = (dma == GTA4L_EMMC_BLOCK_DMA_ON);
	live = gta4l_emmc_block_live_select(
	    liveTokens != 0, liveValue, liveTokens > 1u,
	    slowTokens != 0, slowValue, slowTokens > 1u,
	    1, value,
	    bulk == GTA4L_EMMC_BLOCK_BULK_ON, bulkValue,
	    dma == GTA4L_EMMC_BLOCK_DMA_ON, dmaValue,
	    speed == GTA4L_EMMC_BLOCK_SPEED_ON,
	    widthhold == GTA4L_EMMC_BLOCK_WIDTHHOLD_ON,
	    widthpub == GTA4L_EMMC_BLOCK_WIDTHPUB_ON);
	if (live == GTA4L_EMMC_BLOCK_LIVE_REFUSED) {
		if (liveTokens > 1u) {
			IOLog("GTA4L-EMMC P5 REFUSED: duplicate "
			    "gta4l-emmc-live token\n");
		} else if (slowTokens > 1u) {
			IOLog("GTA4L-EMMC P5 REFUSED: duplicate "
			    "gta4l-emmc-slow token\n");
		} else if (liveTokens == 0) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-slow "
			    "requires gta4l-emmc-live=1\n");
		} else if (value != GTA4L_EMMC_BLOCK_MODE_REPORT_CHUNKED) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-live "
			    "requires gta4l-emmc-block=3\n");
		} else if (bulk != GTA4L_EMMC_BLOCK_BULK_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-live "
			    "requires gta4l-emmc-bulk=1\n");
		} else if (dma != GTA4L_EMMC_BLOCK_DMA_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-live "
			    "requires gta4l-emmc-dma=1\n");
		} else if ((speed == GTA4L_EMMC_BLOCK_SPEED_ON) ||
		    (widthhold == GTA4L_EMMC_BLOCK_WIDTHHOLD_ON) ||
		    (widthpub == GTA4L_EMMC_BLOCK_WIDTHPUB_ON)) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-live "
			    "conflicts with another diagnostic "
			    "selector\n");
		} else if (liveValue != (int)GTA4L_EMMC_BLOCK_LIVE_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-live "
			    "value must be 1\n");
		} else {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-slow "
			    "value must be 1\n");
		}
		return false;
	}
	liveMode = (live == GTA4L_EMMC_BLOCK_LIVE_ON);
	if (liveMode) {
		slow = gta4l_emmc_block_slow_select(
		    slowTokens != 0, slowValue, slowTokens > 1u,
		    live);
		if (slow == GTA4L_EMMC_BLOCK_SLOW_REFUSED) {
			if (slowTokens > 1u) {
				IOLog("GTA4L-EMMC P5 REFUSED: duplicate "
				    "gta4l-emmc-slow token\n");
			} else if (slowValue !=
			    (int)GTA4L_EMMC_BLOCK_SLOW_ON) {
				IOLog("GTA4L-EMMC P5 REFUSED: "
				    "gta4l-emmc-slow value must be 1\n");
			} else {
				IOLog("GTA4L-EMMC P5 REFUSED: "
				    "gta4l-emmc-slow requires "
				    "gta4l-emmc-live=1\n");
			}
			return false;
		}
		slowMode = (slow == GTA4L_EMMC_BLOCK_SLOW_ON);
	}
	windows = gta4l_emmc_block_windows_select(
	    windowsTokens != 0, windowsValue, windowsTokens > 1u,
	    1, value,
	    (partobsTokens != 0u) || (partcmpTokens != 0u) ||
	    (partreadTokens != 0u) || (deblockTokens != 0u) ||
	    (breakupTokens != 0u) || (sweepTokens != 0u) ||
	    (consumeTokens != 0u) || (widthTokens != 0u) ||
	    (widthholdTokens != 0u) || (widthpubTokens != 0u) ||
	    (speedTokens != 0u) || (bulkTokens != 0u) ||
	    (liveTokens != 0u) || (slowTokens != 0u) ||
	    (conflictTokens != 0u));
	if (windows == GTA4L_EMMC_BLOCK_WINDOWS_REFUSED) {
		if (windowsTokens > 1u) {
			IOLog("GTA4L-EMMC P5 REFUSED: duplicate "
			    "gta4l-emmc-windows token\n");
		} else if (value != GTA4L_EMMC_BLOCK_MODE_REPORT_CHUNKED) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-windows "
			    "requires gta4l-emmc-block=3\n");
		} else if (windowsValue !=
		    (int)GTA4L_EMMC_BLOCK_WINDOWS_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-windows "
			    "value must be 1\n");
		} else {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-windows "
			    "conflicts with another diagnostic selector\n");
		}
		return false;
	}
	windowsMode = (windows == GTA4L_EMMC_BLOCK_WINDOWS_ON);
	verifyMode = false;
	if (verifyTokens != 0) {
		if (!windowsMode) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-verify "
			    "requires gta4l-emmc-windows=1\n");
			return false;
		}
		if (verifyTokens > 1u) {
			IOLog("GTA4L-EMMC P5 REFUSED: duplicate "
			    "gta4l-emmc-verify token\n");
			return false;
		}
		if (verifyValue != 1) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-verify "
			    "value must be 1\n");
			return false;
		}
		verifyMode = true;
	}
	root = gta4l_emmc_block_root_select(
	    rootTokens != 0, rootValue, rootTokens > 1u,
	    1, value, windowsMode ? 1 : 0, verifyMode ? 1 : 0,
	    dmaMode ? 1 : 0,
	    (partobsTokens != 0u) || (partcmpTokens != 0u) ||
	    (partreadTokens != 0u) || (deblockTokens != 0u) ||
	    (breakupTokens != 0u) || (sweepTokens != 0u) ||
	    (consumeTokens != 0u) || (widthTokens != 0u) ||
	    (widthholdTokens != 0u) || (widthpubTokens != 0u) ||
	    (speedTokens != 0u) || (bulkTokens != 0u) ||
	    (liveTokens != 0u) || (slowTokens != 0u) ||
	    (conflictTokens != 0u));
	if (root == GTA4L_EMMC_BLOCK_ROOT_REFUSED) {
		if (rootTokens > 1u) {
			IOLog("GTA4L-EMMC P5 REFUSED: duplicate "
			    "gta4l-emmc-root token\n");
		} else if (value != GTA4L_EMMC_BLOCK_MODE_REPORT_CHUNKED) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-root "
			    "requires gta4l-emmc-block=3\n");
		} else if (!windowsMode || !verifyMode) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-root "
			    "requires gta4l-emmc-windows=1 and "
			    "gta4l-emmc-verify=1\n");
		} else if (!dmaMode) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-root "
			    "requires gta4l-emmc-dma=1\n");
		} else if (rootValue != (int)GTA4L_EMMC_BLOCK_ROOT_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-root "
			    "value must be 1\n");
		} else {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-root "
			    "conflicts with another diagnostic selector\n");
		}
		return false;
	}
	rootMode = (root == GTA4L_EMMC_BLOCK_ROOT_ON);
	vread = gta4l_emmc_block_vread_select(
	    vreadTokens != 0, vreadValue, vreadTokens > 1u,
	    1, value, windowsMode ? 1 : 0, verifyMode ? 1 : 0,
	    dmaMode ? 1 : 0, root == GTA4L_EMMC_BLOCK_ROOT_ON,
	    (partobsTokens != 0u) || (partcmpTokens != 0u) ||
	    (partreadTokens != 0u) || (deblockTokens != 0u) ||
	    (breakupTokens != 0u) || (sweepTokens != 0u) ||
	    (consumeTokens != 0u) || (widthTokens != 0u) ||
	    (widthholdTokens != 0u) || (widthpubTokens != 0u) ||
	    (speedTokens != 0u) || (bulkTokens != 0u) ||
	    (liveTokens != 0u) || (slowTokens != 0u) ||
	    (conflictTokens != 0u));
	if (vread == GTA4L_EMMC_BLOCK_VREAD_REFUSED) {
		if (vreadTokens > 1u) {
			IOLog("GTA4L-EMMC P5 REFUSED: duplicate "
			    "gta4l-emmc-vread token\n");
		} else if (value != GTA4L_EMMC_BLOCK_MODE_REPORT_CHUNKED) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-vread "
			    "requires gta4l-emmc-block=3\n");
		} else if (!windowsMode || !verifyMode || !dmaMode) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-vread "
			    "requires gta4l-emmc-windows=1, "
			    "gta4l-emmc-verify=1 and gta4l-emmc-dma=1\n");
		} else if (rootMode) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-vread "
			    "and gta4l-emmc-root are mutually exclusive\n");
		} else if (vreadValue != (int)GTA4L_EMMC_BLOCK_VREAD_ON) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-vread "
			    "value must be 1\n");
		} else {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-vread "
			    "conflicts with another diagnostic selector\n");
		}
		return false;
	}
	vreadMode = (vread == GTA4L_EMMC_BLOCK_VREAD_ON);
	/* The run cache is a behaviour modifier, not a rung: it is accepted on
	 * any rung and only changes verifiedWindowRead(). The default stays
	 * off (the S5z36 read path), which measured faster on the device. */
	runcache = GTA4L_EMMC_BLOCK_RUNCACHE_OFF;
	if (runcacheTokens != 0) {
		if (runcacheTokens > 1u) {
			IOLog("GTA4L-EMMC P5 REFUSED: duplicate "
			    "gta4l-emmc-runcache token\n");
			return false;
		}
		if ((runcacheParsed == 0) ||
		    ((runcacheValue != GTA4L_EMMC_BLOCK_RUNCACHE_OFF) &&
		    (runcacheValue != GTA4L_EMMC_BLOCK_RUNCACHE_ON))) {
			IOLog("GTA4L-EMMC P5 REFUSED: gta4l-emmc-runcache "
			    "value must be 0 or 1\n");
			return false;
		}
		runcache = runcacheValue;
	}
	runCacheMode = (runcache == GTA4L_EMMC_BLOCK_RUNCACHE_ON);
	if (widthMode) {
		/* The reference and observed copies never alias: the reference
		 * is filled only by the pre-switch 1-bit read, the observed
		 * copy only by the post-switch 4-bit read. Both are copied out
		 * of the block core, so no descriptor is built from them. */
		widthReference = (uint8_t *)IOMallocAligned(
		    GTA4L_EMMC_BLOCK_WIDTH_CASE_BYTES, PAGE_SIZE);
		if (widthReference == nullptr) {
			IOLog("GTA4L-EMMC P5 FAILED: width reference "
			    "buffer allocation\n");
			return false;
		}
		widthObserved = (uint8_t *)IOMallocAligned(
		    GTA4L_EMMC_BLOCK_WIDTH_CASE_BYTES, PAGE_SIZE);
		if (widthObserved == nullptr) {
			IOLog("GTA4L-EMMC P5 FAILED: width observed "
			    "buffer allocation\n");
			return false;
		}
		bzero(widthReference, GTA4L_EMMC_BLOCK_WIDTH_CASE_BYTES);
		bzero(widthObserved, GTA4L_EMMC_BLOCK_WIDTH_CASE_BYTES);
	}
	if (partReadMode) {
		/* Every case is copied through one page-aligned buffer so the
		 * descriptor never straddles a page boundary and every
		 * request is a whole number of media blocks. */
		partreadBuffer = (uint8_t *)IOMallocAligned(
		    GTA4L_EMMC_BLOCK_PARTREAD_MAX_BYTES, PAGE_SIZE);
		if (partreadBuffer == nullptr) {
			IOLog("GTA4L-EMMC P5 FAILED: partread buffer "
			    "allocation\n");
			return false;
		}
	}
	if (deblockMode) {
		/* Every case is copied through one page-aligned buffer so the
		 * descriptor never straddles a page boundary; the deblocker
		 * writes only the requested bytes into it and discards the
		 * aligned excess into its own scratch. */
		deblockBuffer = (uint8_t *)IOMallocAligned(
		    GTA4L_EMMC_BLOCK_DEBLOCK_MAX_BYTES, PAGE_SIZE);
		if (deblockBuffer == nullptr) {
			IOLog("GTA4L-EMMC P5 FAILED: deblock buffer "
			    "allocation\n");
			return false;
		}
	}
	if (breakupMode) {
		/* Every case is copied through one page-aligned buffer so the
		 * breaker sees the same deterministic page-aligned span on
		 * every stage; it covers the largest requested length and the
		 * largest aligned span. */
		breakupBuffer = (uint8_t *)IOMallocAligned(
		    GTA4L_EMMC_BLOCK_BREAKUP_MAX_BYTES, PAGE_SIZE);
		if (breakupBuffer == nullptr) {
			IOLog("GTA4L-EMMC P5 FAILED: breakup buffer "
			    "allocation\n");
			return false;
		}
	}
	if (sweepMode) {
		/* The reference and media buffers never alias: the reference
		 * is filled only by the direct CMD17 helper under the
		 * controller gate, the media buffer only by the media-path
		 * read. Both cover the largest case and start page-aligned. */
		sweepReference = (uint8_t *)IOMallocAligned(
		    GTA4L_EMMC_BLOCK_SWEEP_MAX_BYTES, PAGE_SIZE);
		if (sweepReference == nullptr) {
			IOLog("GTA4L-EMMC P5 FAILED: sweep reference "
			    "buffer allocation\n");
			return false;
		}
		sweepBuffer = (uint8_t *)IOMallocAligned(
		    GTA4L_EMMC_BLOCK_SWEEP_MAX_BYTES, PAGE_SIZE);
		if (sweepBuffer == nullptr) {
			IOLog("GTA4L-EMMC P5 FAILED: sweep media "
			    "buffer allocation\n");
			return false;
		}
	}
	if (partCmpMode) {
		/* The exact comparator's array, GPT copies and media
		 * snapshots are too large for the driver object. The
		 * report thread owns one bounded scratch allocation. */
		partmapScratch = (struct gta4l_emmc_block_partmap_scratch *)
		    IOMalloc(sizeof(*partmapScratch));
		if (partmapScratch == nullptr) {
			IOLog("GTA4L-EMMC P5 FAILED: partmap scratch "
			    "allocation\n");
			return false;
		}
		/* The comparator's reads are copied through this buffer so
		 * every descriptor starts on a kernel page boundary. The
		 * class members are not page-contained, and a sub-block
		 * first segment is truncated to zero by the storage
		 * driver before the adapter is called. */
		partmapDma = (uint8_t *)IOMallocAligned(
		    GTA4L_EMMC_BLOCK_PARTMAP_DMA_BYTES, PAGE_SIZE);
		if (partmapDma == nullptr) {
			IOLog("GTA4L-EMMC P5 FAILED: partmap DMA "
			    "allocation\n");
			return false;
		}
	}

	if (!IOBlockStorageDevice::start(provider)) {
		return false;
	}
	gate = IOLockAlloc();
	if (gate == nullptr) {
		IOLog("GTA4L-EMMC P5 FAILED: lock allocation\n");
		return false;
	}
	reportLock = IOLockAlloc();
	if (reportLock == nullptr) {
		IOLog("GTA4L-EMMC P5 FAILED: report lock allocation\n");
		IOLockFree(gate);
		gate = nullptr;
		return false;
	}
	reportBuffer = (char *)IOMalloc(2u * GTA4L_EMMC_BLOCK_REPORT_BYTES);
	if (reportBuffer == nullptr) {
		IOLog("GTA4L-EMMC P5 FAILED: report buffer allocation\n");
		IOLockFree(reportLock);
		reportLock = nullptr;
		IOLockFree(gate);
		gate = nullptr;
		return false;
	}
	watchdogBuffer = reportBuffer + GTA4L_EMMC_BLOCK_REPORT_BYTES;
	watchdogReport = (struct gta4l_emmc_block_report *)IOMalloc(
	    sizeof(*watchdogReport));
	if (watchdogReport == nullptr) {
		IOLog("GTA4L-EMMC P5 FAILED: watchdog report allocation\n");
		IOFree(reportBuffer, 2u * GTA4L_EMMC_BLOCK_REPORT_BYTES);
		reportBuffer = nullptr;
		watchdogBuffer = nullptr;
		IOLockFree(reportLock);
		reportLock = nullptr;
		IOLockFree(gate);
		gate = nullptr;
		return false;
	}
	reportMode = true;
	chunkedMode = (mode == GTA4L_EMMC_BLOCK_SELECT_REPORT_CHUNKED);
	if (chunkedMode || windowsMode) {
		/* One 64-block CMD18 reads into this bounce. The buffer
		 * is too large for the adapter instance, so it is
		 * allocated with the same checked failure path as the
		 * report buffers. Windows use it so a verified 32 KiB
		 * group is one multi-block read rather than eight
		 * single-block commands. */
		chunk = (uint8_t *)IOMallocAligned(
		    GTA4L_EMMC_BLOCK_CHUNK_BYTES, PAGE_SIZE);
		if (chunk == nullptr) {
			IOLog("GTA4L-EMMC P5 FAILED: chunk buffer "
			    "allocation\n");
			return false;
		}
	}
	if (!initializeHardware()) {
		panicWithReport();
		return false;
	}

	if ((speedMode || bulkMode || windowsMode) && !slowMode) {
		int speedRc;
#ifdef GTA4L_EMMC_BLOCK_HOST_TEST
		if (gta4l_test_speed_hook != nullptr) {
			gta4l_test_speed_hook(GTA4L_TEST_SPEED_PHASE_START);
		}
#endif

		/* S1 B2 start path: one 4 KiB window allocation, the 1-bit
		 * EXT_CSD baseline, HS entry at 50 MHz, the verified 8-bit
		 * switch with a 4-bit fallback only after a verified
		 * rollback, then the inherited LBA-1 baseline at the final
		 * mode. The one start budget is armed after hardware init
		 * and cleared on every exit before publication. S2 bulk
		 * reuses the same start path. */
		IOLockLock(reportLock);
		report.speed = 1u;
		report.bulk = bulkMode ? 1u : 0u;
		report.speed_hs = 0u;
		report.speed_wtry = GTA4L_EMMC_BLOCK_SPEED_BITS_8;
		report.speed_wid = 1u;
		report.speed_wfall = 0u;
		report.speed_wroll = 0u;
		report.speed_base = 0u;
		report.speed_fail_stage =
		    GTA4L_EMMC_BLOCK_SPEED_STAGE_NONE;
		report.speed_fail_status = 0;
		speedFailValid = 0;
		speedFailIndex = 0;
		speedFailError = 0;
		speedFailNormal = 0;
		speedFailPresent = 0;
		speedFailStep = 0;
		IOLockUnlock(reportLock);

		speedWindow = (uint8_t *)IOMallocContiguous(
		    GTA4L_EMMC_BLOCK_SPEED_WINDOW_BYTES, PAGE_SIZE,
		    nullptr);
		if (speedWindow == nullptr) {
			IOLog("GTA4L-EMMC P5 FAILED: speed window "
			    "allocation\n");
			speedLatchFailure(
			    GTA4L_EMMC_BLOCK_SPEED_STAGE_ALLOC, 0);
			panicWithReport();
			return false;
		}
		bzero(speedWindow, GTA4L_EMMC_BLOCK_SPEED_WINDOW_BYTES);

		gta4l_emmc_deadline_arm(&host,
		    GTA4L_EMMC_BLOCK_SPEED_BUDGET_MS);

		IOLockLock(gate);
		speedRc = gta4l_emmc_read_ext_csd(&host, speedBaseline);
		IOLockUnlock(gate);
		if (speedRc != GTA4L_EMMC_OK) {
			gta4l_emmc_deadline_clear(&host);
			speedLatchFailure(
			    GTA4L_EMMC_BLOCK_SPEED_STAGE_BASELINE,
			    speedRc);
			panicWithReport();
			return false;
		}

		bzero(&speedHs, sizeof(speedHs));
		IOLockLock(gate);
		speedRc = gta4l_emmc_set_hs_timing(&host, 1u,
		    &speedHs);
		IOLockUnlock(gate);
		speedRecordHs(&speedHs);
		if ((speedRc != GTA4L_EMMC_OK) ||
		    (speedHs.hs_before != 0u) ||
		    (speedHs.hs_after != 1u) ||
		    (speedHs.switch_result != GTA4L_EMMC_OK) ||
		    (speedHs.clock_result != GTA4L_EMMC_OK) ||
		    ((speedHs.rcg_after &
		    (GTA4L_EMMC_RCG_SRC_SEL_MASK |
		    GTA4L_EMMC_RCG_SRC_DIV_MASK |
		    GTA4L_EMMC_RCG_MODE_MASK)) !=
		    (GTA4L_EMMC_RCG_50M_CFG &
		    (GTA4L_EMMC_RCG_SRC_SEL_MASK |
		    GTA4L_EMMC_RCG_SRC_DIV_MASK |
		    GTA4L_EMMC_RCG_MODE_MASK)))) {
			gta4l_emmc_deadline_clear(&host);
			speedLatchFailure(
			    GTA4L_EMMC_BLOCK_SPEED_STAGE_HS,
			    (speedRc != GTA4L_EMMC_OK) ? speedRc :
			    (speedHs.switch_result != GTA4L_EMMC_OK) ?
			    speedHs.switch_result :
			    (speedHs.clock_result != GTA4L_EMMC_OK) ?
			    speedHs.clock_result : GTA4L_EMMC_ERR_TIMING);
			(void)speedRecover();
			if (speedGateTimedOut) {
				panicWithReportNoGate();
			} else {
				panicWithReport();
			}
			return false;
		}
		IOLockLock(reportLock);
		speedClockHz = GTA4L_EMMC_BLOCK_SPEED_CLOCK_HZ;
		report.speed_hs = 1u;
		IOLockUnlock(reportLock);

		bzero(&speedSwitch, sizeof(speedSwitch));
		bzero(&speedFallback, sizeof(speedFallback));
		IOLockLock(gate);
		speedRc = gta4l_emmc_set_bus_width_verified(&host,
		    GTA4L_EMMC_BLOCK_SPEED_BITS_8, &speedSwitch);
		IOLockUnlock(gate);
		speedRecordSwitch(&speedSwitch,
		    GTA4L_EMMC_BLOCK_SPEED_BITS_8, false);
		if ((speedRc != GTA4L_EMMC_OK) ||
		    (speedSwitch.verified != 1u) ||
		    ((speedSwitch.host_after &
		    GTA4L_EMMC_HOST_CONTROL_8BIT) !=
		    GTA4L_EMMC_HOST_CONTROL_8BIT) ||
		    (host.bus_width !=
		    GTA4L_EMMC_EXT_CSD_BUS_WIDTH_8)) {
			if ((speedSwitch.cmd6_attempts < 1u) ||
			    (speedSwitch.rollback_result !=
			    GTA4L_EMMC_OK)) {
				/* No switch was issued, or the rollback
				 * itself could not be verified. Both are
				 * terminal: no 4-bit fallback after
				 * ERR_WIDTH_RESTORE or unknown framing. */
				gta4l_emmc_deadline_clear(&host);
				speedLatchFailure(
				    GTA4L_EMMC_BLOCK_SPEED_STAGE_WIDTH,
				    (speedRc != GTA4L_EMMC_OK) ? speedRc :
				    speedSwitch.switch_result);
				(void)speedRecover();
				if (speedGateTimedOut) {
					panicWithReportNoGate();
				} else {
					panicWithReport();
				}
				return false;
			}
			IOLockLock(reportLock);
			report.speed_wfall = 1u;
			report.speed_wroll = 1u;
			IOLockUnlock(reportLock);
			IOLockLock(gate);
			speedRc = gta4l_emmc_set_bus_width_verified(
			    &host, GTA4L_EMMC_BLOCK_SPEED_BITS_4,
			    &speedFallback);
			IOLockUnlock(gate);
			speedRecordSwitch(&speedFallback,
			    GTA4L_EMMC_BLOCK_SPEED_BITS_4, true);
			if ((speedRc != GTA4L_EMMC_OK) ||
			    (speedFallback.verified != 1u) ||
			    ((speedFallback.host_after &
			    GTA4L_EMMC_HOST_CONTROL_4BIT) !=
			    GTA4L_EMMC_HOST_CONTROL_4BIT) ||
			    (host.bus_width !=
			    GTA4L_EMMC_EXT_CSD_BUS_WIDTH_4)) {
				gta4l_emmc_deadline_clear(&host);
				speedLatchFailure(
				    GTA4L_EMMC_BLOCK_SPEED_STAGE_FALLBACK,
				    (speedRc != GTA4L_EMMC_OK) ?
				    speedRc :
				    speedFallback.switch_result);
				(void)speedRecover();
				if (speedGateTimedOut) {
					panicWithReportNoGate();
				} else {
					panicWithReport();
				}
				return false;
			}
		}
	}

	if ((speedMode || bulkMode || windowsMode) && !slowMode &&
	    (host.bus_width == GTA4L_EMMC_EXT_CSD_BUS_WIDTH_8)) {
		uint32_t ddr52 = 2u;

		/* Default keep DDR52; 1 = bounded test that returns to SDR,
		 * 0 = leave SDR. A failed attempt can never break a normal boot. */
		(void)PE_parse_boot_argn("gta4l-emmc-ddr52", &ddr52,
		    sizeof(ddr52));
		if ((ddr52 == 1u) || (ddr52 == 2u)) {
			struct gta4l_emmc_ddr_result speedDdr;
			int ddrRc;

			bzero(&speedDdr, sizeof(speedDdr));
			IOLockLock(gate);
			ddrRc = gta4l_emmc_set_ddr52(&host, &speedDdr);
			IOLockUnlock(gate);
			if (ddrRc != GTA4L_EMMC_OK) {
				IOLog("GTA4L-EMMC DDR52: rc=%d sw=%d clk=%d "
				    "ver=%d reverted=%u bus=%u hz=%u\n",
				    ddrRc, speedDdr.switch_result,
				    speedDdr.clock_result,
				    speedDdr.verify_result,
				    speedDdr.reverted, speedDdr.bus_after,
				    host.clock_hz);
				if (speedDdr.reverted == 0u) {
					/* The card may still be on the DDR
					 * width: continuing would corrupt the
					 * store. */
					gta4l_emmc_deadline_clear(&host);
					panic("GTA4L-EMMC DDR52 revert "
					    "failed sw=%d clk=%d ver=%d "
					    "bus=%u hz=%u",
					    speedDdr.switch_result,
					    speedDdr.clock_result,
					    speedDdr.verify_result,
					    speedDdr.bus_after,
					    host.clock_hz);
					return false;
				}
			} else if (ddr52 == 1u) {
				/* Bounded test: one known block at DDR, then
				 * back to SDR and the same block again. The
				 * boot continues at SDR either way; a failed
				 * revert or a read mismatch stops here where
				 * the panic screen is available. */
				/* 128 KiB in one CMD18 data phase: closer to
				 * the window reads than a single block. */
				const uint32_t testBlocks = 256u;
				const uint64_t testBytes =
				    (uint64_t)testBlocks * 512u;
				uint8_t *ddrTest = (uint8_t *)IOMallocAligned(
				    (vm_size_t)testBytes, PAGE_SIZE);
				uint8_t *sdrTest = (uint8_t *)IOMallocAligned(
				    (vm_size_t)testBytes, PAGE_SIZE);
				int ddrRead = -1;
				int sdrRead = -1;
				int clearRc = -1;

				if ((ddrTest == nullptr) ||
				    (sdrTest == nullptr)) {
					if (ddrTest != nullptr) {
						IOFreeAligned(ddrTest,
						    testBytes);
					}
					if (sdrTest != nullptr) {
						IOFreeAligned(sdrTest,
						    testBytes);
					}
					gta4l_emmc_deadline_clear(&host);
					panic("GTA4L-EMMC DDR52: test "
					    "buffer");
					return false;
				}
				IOLockLock(gate);
				ddrRead = gta4l_emmc_read_multi(&host,
				    GTA4L_EMMC_BLOCK_REPORT_LBA,
				    testBlocks, ddrTest);
				IOLockUnlock(gate);
				IOLockLock(gate);
				clearRc = gta4l_emmc_clear_ddr52(&host,
				    &speedDdr);
				IOLockUnlock(gate);
				IOLockLock(gate);
				sdrRead = gta4l_emmc_read_multi(&host,
				    GTA4L_EMMC_BLOCK_REPORT_LBA,
				    testBlocks, sdrTest);
				IOLockUnlock(gate);
				if ((ddrRead != 0) || (clearRc != 0) ||
				    (sdrRead != 0) ||
				    (memcmp(ddrTest, sdrTest,
				    (size_t)testBytes) != 0)) {
					uint64_t bad = 0u;
					uint64_t badOffset = 0u;
					uint64_t index;

					if ((ddrRead == 0) &&
					    (sdrRead == 0)) {
						for (index = 0u;
						    index < testBytes;
						    index++) {
							if (ddrTest[index] !=
							    sdrTest[index]) {
								if (bad == 0u) {
									badOffset =
									    index;
								}
								bad++;
							}
						}
					}
					IOLog("GTA4L-EMMC DDR52 test: r=%d "
					    "clear=%d s=%d reverted=%u "
					    "bad=%u off=%u\n",
					    ddrRead, clearRc, sdrRead,
					    speedDdr.reverted,
					    (unsigned)bad,
					    (unsigned)badOffset);
					gta4l_emmc_deadline_clear(&host);
					/* No free: the panic is the result and
					 * keeps the two buffers for the dump. */
					panic("GTA4L-EMMC DDR52 test failed "
					    "r=%d clear=%d s=%d bad=%u "
					    "off=%u",
					    ddrRead, clearRc, sdrRead,
					    (unsigned)bad,
					    (unsigned)badOffset);
					return false;
				}
				IOFreeAligned(ddrTest, testBytes);
				IOFreeAligned(sdrTest, testBytes);
				g_store_ddr_test = 1u;
				IOLog("GTA4L-EMMC DDR52: 128 KiB matched "
				    "at SDR; bus=%u hz=%u\n",
				    host.bus_width, host.clock_hz);
			} else {
				IOLog("GTA4L-EMMC DDR52: active bus=%u "
				    "hz=%u\n", speedDdr.bus_after,
				    host.clock_hz);
			}
		}
	}

	if ((speedMode || bulkMode || windowsMode) && !slowMode) {
		uint8_t modeExt[GTA4L_EMMC_EXT_CSD_BYTES];
		uint8_t modeWidth = host.bus_width;

		/* Capture the mode here as well as in storeOpen: a boot that
		 * never opens the store must still report hs/bw/ddr/clk. The
		 * EXT_CSD parse clobbers bus_width from the write-only byte
		 * 183, so the saved value is used. */
		IOLockLock(gate);
		if (gta4l_emmc_read_ext_csd(&host, modeExt) ==
		    GTA4L_EMMC_OK) {
			g_store_hs_timing =
			    modeExt[GTA4L_EMMC_EXT_CSD_HS_TIMING_OFF];
		}
		IOLockUnlock(gate);
		g_store_bus_width = modeWidth;
		g_store_ddr = ((gta4l_emmc_read_host_control2(&host) &
		    GTA4L_EMMC_HOST_CONTROL2_UHS_MASK) ==
		    GTA4L_EMMC_HOST_CONTROL2_UHS_DDR50) ? 1u : 0u;
		g_store_clock_hz = host.clock_hz;
	}

	if (widthholdMode || widthpubMode) {
		/* The 1-bit reference and the 4-bit observed window never
		 * alias. Both are page-aligned and contiguous so the media
		 * descriptors are DMA-safe; only the block-core reference
		 * path uses the copy-out capture. The report buffer and
		 * gate exist here, so a pre-switch allocation failure is
		 * reportable instead of a silent start refusal. */
		widthholdReference = (uint8_t *)IOMallocContiguous(
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BYTES, PAGE_SIZE,
		    nullptr);
		if (widthholdReference == nullptr) {
			IOLog("GTA4L-EMMC P5 FAILED: widthhold reference "
			    "buffer allocation\n");
			widthholdLatchFailure(
			    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_ALLOC,
			    0, 0, nullptr);
			panicWithReport();
			return false;
		}
		widthholdObserved = (uint8_t *)IOMallocContiguous(
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BYTES, PAGE_SIZE,
		    nullptr);
		if (widthholdObserved == nullptr) {
			IOLog("GTA4L-EMMC P5 FAILED: widthhold observed "
			    "buffer allocation\n");
			widthholdLatchFailure(
			    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_ALLOC,
			    0, 0, nullptr);
			panicWithReport();
			return false;
		}
		bzero(widthholdReference,
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BYTES);
		bzero(widthholdObserved,
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BYTES);
	}

	if (widthMode) {
		int widthRc;

		/* N10.16 pre-watchdog sequence: 1-bit EXT_CSD baseline,
		 * 1-bit reference read of the pinned BOOT window, then the
		 * verified 4-bit switch. Any failure stops before
		 * publication. ERR_WIDTH_RESTORE is terminal unknown
		 * framing: no further read and no extra recovery. */
		IOLockLock(reportLock);
		report.width = 1;
		report.width_cases = GTA4L_EMMC_BLOCK_WIDTH_CASES;
		report.width_complete = 0;
		report.width_reason =
		    GTA4L_EMMC_BLOCK_WIDTH_REASON_NONE;
		report.width_limit = GTA4L_EMMC_BLOCK_MAX_BLOCKS;
		report.width_segments = 1u;
		report.width_capacity = capacityBlocks;
		IOLockUnlock(reportLock);
		IOLockLock(gate);
		widthRc = gta4l_emmc_read_ext_csd(&host, widthBaseline);
		if (widthRc != GTA4L_EMMC_OK) {
			IOLockUnlock(gate);
			widthLatchFailure(
			    GTA4L_EMMC_BLOCK_WIDTH_REASON_BASELINE,
			    widthRc, 0, nullptr);
			panicWithReport();
			return false;
		}
		if (!readWidthWindow(widthReference, &widthRefStatus,
		    &widthRefActual, &widthRefSubrequests, &widthRefBlocks,
		    &widthRefMax, &widthRefStopOk)) {
			IOLockUnlock(gate);
			widthLatchFailure(
			    GTA4L_EMMC_BLOCK_WIDTH_REASON_PREREAD,
			    (int32_t)widthRefStatus, widthRefActual,
			    nullptr);
			panicWithReport();
			return false;
		}
		gta4l_emmc_block_sha256(widthReference,
		    GTA4L_EMMC_BLOCK_WIDTH_CASE_BYTES,
		    widthReferenceDigest);
		bzero(&widthSwitch, sizeof(widthSwitch));
		widthRc = gta4l_emmc_set_bus_width_verified(&host,
		    GTA4L_EMMC_BLOCK_WIDTH_BITS_4, &widthSwitch);
		widthRecordSwitch(&widthSwitch);
		IOLockUnlock(gate);
		if ((widthRc != GTA4L_EMMC_OK) ||
		    (widthSwitch.verified != 1u) ||
		    (widthSwitch.switch_result != GTA4L_EMMC_OK) ||
		    ((widthSwitch.host_after &
		    GTA4L_EMMC_HOST_CONTROL_4BIT) !=
		    GTA4L_EMMC_HOST_CONTROL_4BIT) ||
		    (host.bus_width !=
		    GTA4L_EMMC_EXT_CSD_BUS_WIDTH_4)) {
			widthLatchFailure(
			    GTA4L_EMMC_BLOCK_WIDTH_REASON_SWITCH,
			    (widthRc != GTA4L_EMMC_OK) ? widthRc :
			    widthSwitch.switch_result, 0, nullptr);
			panicWithReport();
			return false;
		}
	}

	if (widthholdMode || widthpubMode) {
		int widthholdRc;

		/* N10.17 pre-watchdog sequence: 1-bit EXT_CSD baseline,
		 * 1-bit 8-block reference window, then the verified 4-bit
		 * switch. A pre-switch cancellation is quiet; every
		 * post-switch exit reverts and reports. */
		IOLockLock(reportLock);
		report.widthhold = 1u;
		report.widthpub = widthpubMode ? 1u : 0u;
		report.widthpub_pub = 0u;
		report.widthhold_cases = widthholdCaseCount();
		report.widthhold_complete = 0u;
		report.widthhold_reason =
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE;
		report.widthhold_limit = GTA4L_EMMC_BLOCK_MAX_BLOCKS;
		report.widthhold_segments = 1u;
		report.widthhold_capacity = capacityBlocks;
		report.widthhold_refs = 1u;
		report.widthhold_refbytes =
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BYTES;
		report.widthhold_refblocks =
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BLOCKS;
		IOLockUnlock(reportLock);
		if (reportCancel) {
			return false;
		}
		IOLockLock(gate);
		widthholdRc = gta4l_emmc_read_ext_csd(&host,
		    widthBaseline);
		if (widthholdRc != GTA4L_EMMC_OK) {
			IOLockUnlock(gate);
			widthholdLatchFailure(
			    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_BASELINE,
			    widthholdRc, 0, nullptr);
			panicWithReport();
			return false;
		}
		if (!readWidthholdReference()) {
			IOLockUnlock(gate);
			widthholdLatchFailure(
			    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_PREREAD,
			    (int32_t)widthholdRefStatus,
			    widthholdRefActual, nullptr);
			panicWithReport();
			return false;
		}
		gta4l_emmc_block_sha256(widthholdReference,
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BYTES,
		    widthholdReferenceDigest);
		IOLockLock(reportLock);
		memcpy(report.widthhold_refdigest,
		    widthholdReferenceDigest,
		    sizeof(report.widthhold_refdigest));
		IOLockUnlock(reportLock);
		if (reportCancel) {
			IOLockUnlock(gate);
			return false;
		}
		bzero(&widthholdSwitch, sizeof(widthholdSwitch));
		widthholdRc = gta4l_emmc_set_bus_width_verified(&host,
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_BITS_4,
		    &widthholdSwitch);
		widthholdRecordSwitch(&widthholdSwitch);
		IOLockUnlock(gate);
		if ((widthholdRc != GTA4L_EMMC_OK) ||
		    (widthholdSwitch.verified != 1u) ||
		    (widthholdSwitch.switch_result != GTA4L_EMMC_OK) ||
		    ((widthholdSwitch.host_after &
		    GTA4L_EMMC_HOST_CONTROL_4BIT) !=
		    GTA4L_EMMC_HOST_CONTROL_4BIT) ||
		    (host.bus_width !=
		    GTA4L_EMMC_EXT_CSD_BUS_WIDTH_4)) {
			widthholdLatchFailure(
			    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_SWITCH,
			    (widthholdRc != GTA4L_EMMC_OK) ? widthholdRc :
			    widthholdSwitch.switch_result, 0, nullptr);
			panicWithReport();
			return false;
		}
	}

	IOLockLock(gate);
	baselineResult = gta4l_emmc_read_block(&host,
	    GTA4L_EMMC_BLOCK_REPORT_LBA, baseline);
	if (baselineResult == 0) {
		baselineSum = gta4l_emmc_block_sum(baseline,
		    GTA4L_EMMC_BLOCK_BYTES);
		baselineValid = true;
	}
	IOLockUnlock(gate);
	if (baselineResult != 0) {
		if ((speedMode || bulkMode || windowsMode) && !slowMode) {
			/* The inherited LBA-1 baseline runs at the final
			 * S1 mode. A failure is BASE: fail closed after the
			 * combined revert under its own budget. */
			gta4l_emmc_deadline_clear(&host);
			speedLatchFailure(
			    GTA4L_EMMC_BLOCK_SPEED_STAGE_BASE,
			    baselineResult);
			(void)speedRecover();
			if (speedGateTimedOut) {
				panicWithReportNoGate();
			} else {
				panicWithReport();
			}
			return false;
		}
		if (widthMode) {
			/* The existing baseline read runs at the new width. A
			 * failure here is a 4-bit read failure: fail closed
			 * and preserve the first width-stage failure. */
			widthLatchFailure(
			    GTA4L_EMMC_BLOCK_WIDTH_REASON_READ,
			    baselineResult, 0, nullptr);
		}
		if (widthholdMode || widthpubMode) {
			/* The inherited LBA-1 baseline runs at 4-bit but is
			 * not part of the sustained-read counters. A failure
			 * is BASE4: fail closed after a verified revert. */
			widthholdLatchFailure(
			    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_BASE4,
			    baselineResult, 0, nullptr);
			(void)widthholdSynchronousRecover();
			if (widthholdGateTimedOut) {
				panicWithReportNoGate();
			} else {
				panicWithReport();
			}
			return false;
		}
		report.rc = (uint32_t)baselineResult;
		report.stop = 11;
		report.fail_valid = 1;
		report.fail_stage = host.last_step;
		report.fail_code = baselineResult;
		panicWithReport();
		return false;
	}

	if (speedMode || bulkMode || windowsMode) {
		/* The LBA-1 baseline is the last operation under the start
		 * budget. Clear it before any publication work. */
		gta4l_emmc_deadline_clear(&host);
		IOLockLock(reportLock);
		report.speed_base = 1u;
		speedBaseValid = true;
		IOLockUnlock(reportLock);
	}

	if (!setProperty(kIOMaximumBlockCountReadKey,
	    (unsigned long long)(sweepMode ?
	    GTA4L_EMMC_BLOCK_SWEEP_READ_BLOCKS : breakupMode ?
	    GTA4L_EMMC_BLOCK_BREAKUP_READ_BLOCKS :
	    GTA4L_EMMC_BLOCK_MAX_BLOCKS), 32)) {
		IOLog("GTA4L-EMMC P5 FAILED: block limit property\n");
		if (slowMode) {
			speedLatchFailure(
			    GTA4L_EMMC_BLOCK_SPEED_STAGE_ADVERT, 0);
			online = false;
			panicWithReport();
			return false;
		}
		if (speedMode || bulkMode || windowsMode) {
			speedLatchFailure(
			    GTA4L_EMMC_BLOCK_SPEED_STAGE_ADVERT, 0);
			(void)speedRecover();
			if (speedGateTimedOut) {
				panicWithReportNoGate();
			} else {
				panicWithReport();
			}
			return false;
		}
		if (widthholdMode || widthpubMode) {
			widthholdFatal(
			    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_ADVERT,
			    0);
		}
		return false;
	}
	if (!setProperty(kIOMaximumByteCountReadKey,
	    (unsigned long long)(sweepMode ?
	    GTA4L_EMMC_BLOCK_SWEEP_READ_MAX_BYTES : breakupMode ?
	    GTA4L_EMMC_BLOCK_BREAKUP_READ_MAX_BYTES :
	    GTA4L_EMMC_BLOCK_MAX_BYTES), 32)) {
		IOLog("GTA4L-EMMC P5 FAILED: byte limit property\n");
		if (slowMode) {
			speedLatchFailure(
			    GTA4L_EMMC_BLOCK_SPEED_STAGE_ADVERT, 0);
			online = false;
			panicWithReport();
			return false;
		}
		if (speedMode || bulkMode || windowsMode) {
			speedLatchFailure(
			    GTA4L_EMMC_BLOCK_SPEED_STAGE_ADVERT, 0);
			(void)speedRecover();
			if (speedGateTimedOut) {
				panicWithReportNoGate();
			} else {
				panicWithReport();
			}
			return false;
		}
		if (widthholdMode || widthpubMode) {
			widthholdFatal(
			    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_ADVERT,
			    0);
		}
		return false;
	}
	if (!setProperty(kIOMaximumSegmentCountReadKey,
	    (unsigned long long)(sweepMode ?
	    GTA4L_EMMC_BLOCK_SWEEP_SEGMENTS : breakupMode ?
	    GTA4L_EMMC_BLOCK_BREAKUP_SEGMENTS : deblockMode ?
	    GTA4L_EMMC_BLOCK_DEBLOCK_SEGMENTS : windowsMode ?
	    GTA4L_EMMC_BLOCK_VERIFY_SEGMENTS : 1u), 32)) {
		IOLog("GTA4L-EMMC P5 FAILED: segment limit property\n");
		if (slowMode) {
			speedLatchFailure(
			    GTA4L_EMMC_BLOCK_SPEED_STAGE_ADVERT, 0);
			online = false;
			panicWithReport();
			return false;
		}
		if (speedMode || bulkMode || windowsMode) {
			speedLatchFailure(
			    GTA4L_EMMC_BLOCK_SPEED_STAGE_ADVERT, 0);
			(void)speedRecover();
			if (speedGateTimedOut) {
				panicWithReportNoGate();
			} else {
				panicWithReport();
			}
			return false;
		}
		if (widthholdMode || widthpubMode) {
			widthholdFatal(
			    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_ADVERT,
			    0);
		}
		return false;
	}

	online = true;
	registerService();
	registered = true;

	retain();
	reportCancel = false;
	if (speedMode || bulkMode || windowsMode) {
		/* Same ordering as widthhold: the watchdog starts before the
		 * reporter so a thread-start failure still leaves the
		 * terminal report path able to take the combined revert. */
		if (kernel_thread_start(&Gta4lEmmcBlock::watchdogEntry, this,
		    &watchdogThread) != KERN_SUCCESS) {
			release();
			watchdogThread = nullptr;
			IOLog("GTA4L-EMMC P5 WATCHDOG: thread start failed\n");
			if (slowMode) {
				speedLatchFailure(
				    GTA4L_EMMC_BLOCK_SPEED_STAGE_THREAD,
				    16);
				online = false;
				panicWithReport();
				return false;
			}
			speedFatal(GTA4L_EMMC_BLOCK_SPEED_STAGE_THREAD, 16);
			return false;
		}
		thread_deallocate(watchdogThread);
		watchdogThread = nullptr;
		retain();
		if (kernel_thread_start(&Gta4lEmmcBlock::reportEntry, this,
		    &reportThread) != KERN_SUCCESS) {
			release();
			if (slowMode) {
				speedLatchFailure(
				    GTA4L_EMMC_BLOCK_SPEED_STAGE_THREAD,
				    16);
				online = false;
				panicWithReport();
				return false;
			}
			speedFatal(GTA4L_EMMC_BLOCK_SPEED_STAGE_THREAD, 16);
			return false;
		}
		thread_deallocate(reportThread);
		reportThread = nullptr;
		reportStarted = true;
		return true;
	}
	if (widthholdMode || widthpubMode) {
		/* The watchdog starts before the reporter so a watchdog
		 * thread-start failure is still a pre-read widthhold exit
		 * that can take the synchronous verified revert. */
		if (kernel_thread_start(&Gta4lEmmcBlock::watchdogEntry, this,
		    &watchdogThread) != KERN_SUCCESS) {
			release();
			watchdogThread = nullptr;
			IOLog("GTA4L-EMMC P5 WATCHDOG: thread start failed\n");
			widthholdFatal(
			    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_THREAD, 16);
			return false;
		}
		thread_deallocate(watchdogThread);
		watchdogThread = nullptr;
		retain();
		if (kernel_thread_start(&Gta4lEmmcBlock::reportEntry, this,
		    &reportThread) != KERN_SUCCESS) {
			release();
			widthholdFatal(
			    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_THREAD, 16);
			return false;
		}
		thread_deallocate(reportThread);
		reportThread = nullptr;
		reportStarted = true;
		return true;
	}
	if (kernel_thread_start(&Gta4lEmmcBlock::reportEntry, this,
	    &reportThread) != KERN_SUCCESS) {
		release();
		report.rc = 16;
		report.stop = 16;
		report.fail_valid = 1;
		report.fail_stage = 1;
		report.fail_code = 16;
		panicWithReport();
		return false;
	}
	thread_deallocate(reportThread);
	reportThread = nullptr;
	reportStarted = true;

	retain();
	if (kernel_thread_start(&Gta4lEmmcBlock::watchdogEntry, this,
	    &watchdogThread) != KERN_SUCCESS) {
		release();
		watchdogThread = nullptr;
		IOLog("GTA4L-EMMC P5 WATCHDOG: thread start failed\n");
		report.rc = 16;
		report.stop = 16;
		report.fail_valid = 1;
		report.fail_stage = 17;
		report.fail_code = 16;
		panicWithReport();
		return false;
	}
	thread_deallocate(watchdogThread);
	watchdogThread = nullptr;
	return true;
}

static int
gta4l_emmc_block_uuid_digit(char value)
{
	if ((value >= '0') && (value <= '9')) {
		return value - '0';
	}
	if ((value >= 'a') && (value <= 'f')) {
		return value - 'a' + 10;
	}
	if ((value >= 'A') && (value <= 'F')) {
		return value - 'A' + 10;
	}
	return -1;
}

static bool
gta4l_emmc_block_uuid_text(const char *text, uint8_t uuid[16])
{
	uint32_t index = 0;
	uint32_t out = 0;

	if (text == nullptr) {
		return false;
	}
	while (text[index] != 0) {
		int high;
		int low;

		if ((index == 8u) || (index == 13u) ||
		    (index == 18u) || (index == 23u)) {
			if (text[index] != '-') {
				return false;
			}
			index++;
			continue;
		}
		if (out >= 32u) {
			return false;
		}
		high = gta4l_emmc_block_uuid_digit(text[index]);
		low = gta4l_emmc_block_uuid_digit(text[index + 1u]);
		if ((high < 0) || (low < 0)) {
			return false;
		}
		uuid[out / 2u] = (uint8_t)((high << 4) | low);
		out += 2u;
		index += 2u;
	}
	return (out == 32u) && (index == 36u);
}

static bool
gta4l_emmc_block_windows_apfs_type(const char *content)
{
	static const char type[] = "7c3457ef-0000-11aa-aa11-00306543ecac";
	uint32_t index;

	if (content == nullptr) {
		return false;
	}
	for (index = 0; index < 36u; index++) {
		char value = content[index];

		if ((value >= 'A') && (value <= 'F')) {
			value = (char)(value - 'A' + 'a');
		}
		if (value != type[index]) {
			return false;
		}
	}
	return content[36] == 0;
}

/* Canonical expected volume UUID for a window label. Unknown labels fail
 * closed instead of inheriting a neighbouring window's identity. */
static const char *
gta4l_windows_expected_uuid(const char *label)
{
	if (label == nullptr) {
		return nullptr;
	}
	if (strcmp(label, "OS") == 0) {
		return GTA4L_EMMC_BLOCK_WINDOWS_OS_UUID;
	}
	if (strcmp(label, "SystemOS") == 0) {
		return GTA4L_EMMC_BLOCK_WINDOWS_SYSTEMOS_UUID;
	}
	return nullptr;
}

/* Find the one globally unique IOMedia whose `UUID` property is exactly the
 * window's canonical string and whose bounded provider chain reaches this
 * window. A second same-UUID object anywhere fails closed, even when only
 * one of them reaches the window. APFS Content is diagnostic only: the raw
 * SystemOS whole-disk container never publishes the GPT Apple_APFS type. */
static bool
gta4l_emmc_block_windows_volume(IOService *window, const char *expected,
    uint8_t uuid[GTA4L_EMMC_BLOCK_WINDOWS_UUID_BYTES], uint32_t *diag)
{
	OSDictionary *matching;
	OSIterator *iterator;
	uint8_t expectedBytes[GTA4L_EMMC_BLOCK_WINDOWS_UUID_BYTES];
	bool windowMatch = false;
	bool found;
	uint32_t globalMatches = 0;
	uint32_t seen = 0;

	if (diag != nullptr) {
		*diag = 0u;
	}
	if ((window == nullptr) || (expected == nullptr) || (uuid == nullptr) ||
	    !gta4l_emmc_block_uuid_text(expected, expectedBytes)) {
		return false;
	}
	matching = IOService::serviceMatching("IOMedia");
	if (matching == nullptr) {
		return false;
	}
	iterator = IOService::getMatchingServices(matching);
	matching->release();
	if (iterator == nullptr) {
		return false;
	}
	while (OSObject *object = iterator->getNextObject()) {
		IOService *media = OSDynamicCast(IOService, object);
		OSString *identity;
		OSString *ownContent;
		IOService *provider;
		uint32_t depth = 0;
		bool apfsParent = false;
		bool mediaSeen = false;
		bool uuidSeen = false;
		bool apfsSeen = false;
		bool uuidMatch = false;
		bool ownApfs = false;

		if (media == nullptr) {
			continue;
		}
		identity = OSDynamicCast(OSString,
		    media->getProperty("UUID"));
		uuidMatch = (identity != nullptr) &&
		    (identity->getCStringNoCopy() != nullptr) &&
		    (strcmp(identity->getCStringNoCopy(), expected) == 0);
		if (uuidMatch) {
			globalMatches++;
		}
		ownContent = OSDynamicCast(OSString,
		    media->getProperty(kIOMediaContentKey));
		ownApfs = (ownContent != nullptr) &&
		    gta4l_emmc_block_windows_apfs_type(
		    ownContent->getCStringNoCopy());
		for (provider = media->getProvider();
		    provider != nullptr; provider = provider->getProvider()) {
			OSString *content;

			if (depth++ >=
			    GTA4L_EMMC_BLOCK_WINDOWS_ANCESTRY_DEPTH) {
				break;
			}
			if (provider == window) {
				mediaSeen = true;
				if (uuidMatch) {
					uuidSeen = true;
					windowMatch = true;
				}
				if (apfsParent || ownApfs) {
					apfsSeen = true;
				}
				break;
			}
			content = OSDynamicCast(OSString,
			    provider->getProperty(kIOMediaContentKey));
			if ((content != nullptr) &&
			    gta4l_emmc_block_windows_apfs_type(
			    content->getCStringNoCopy())) {
				apfsParent = true;
			}
		}
		if (mediaSeen) {
			seen |= GTA4L_EMMC_BLOCK_WINDOWS_DIAG_MEDIA;
			if (uuidSeen) {
				seen |= GTA4L_EMMC_BLOCK_WINDOWS_DIAG_UUID;
			}
			if (apfsSeen) {
				seen |= GTA4L_EMMC_BLOCK_WINDOWS_DIAG_APFS;
			}
		}
	}
	iterator->release();
	if (globalMatches > 1u) {
		seen |= GTA4L_EMMC_BLOCK_WINDOWS_DIAG_DUPLICATE;
	}
	found = (globalMatches == 1u) && windowMatch;
	if (found) {
		memcpy(uuid, expectedBytes, sizeof(expectedBytes));
		seen |= GTA4L_EMMC_BLOCK_WINDOWS_DIAG_ACCEPT;
	}
	if (diag != nullptr) {
		*diag = seen;
	}
	return found;
}

bool
Gta4lEmmcBlock::configureWindow(Gta4lEmmcBlock *owner, const char *name,
    uint64_t absolute, uint64_t bytes)
{
	uint32_t index = 0;

	if ((owner == nullptr) || (name == nullptr) || (name[0] == 0) ||
	    (bytes == 0u) ||
	    ((absolute % GTA4L_EMMC_BLOCK_BYTES) != 0u) ||
	    ((bytes % GTA4L_EMMC_BLOCK_BYTES) != 0u) ||
	    ((bytes / GTA4L_EMMC_BLOCK_BYTES) > 0xffffffffu)) {
		return false;
	}
	while ((index < (GTA4L_EMMC_BLOCK_WINDOWS_NAME_BYTES - 1u)) &&
	    (name[index] != 0)) {
		windowLabel[index] = name[index];
		index++;
	}
	if (name[index] != 0) {
		return false;
	}
	windowLabel[index] = 0;
	windowOwner = owner;
	windowBaseBlock = absolute / GTA4L_EMMC_BLOCK_BYTES;
	capacityBlocks = (uint32_t)(bytes / GTA4L_EMMC_BLOCK_BYTES);
	windowRole = true;
#if GTA4L_EMMC_BLOCK_VERIFY_BUILT
	verifyLock = IOLockAlloc();
	for (index = 0; index < GTA4L_EMMC_BLOCK_RUN_SLOTS; index++) {
		runCache[index] = (uint8_t *)IOMallocAligned(
		    GTA4L_EMMC_BLOCK_RUN_BYTES, PAGE_SIZE);
	}
	if ((verifyLock == nullptr) || (runCache[0] == nullptr) ||
	    (runCache[1] == nullptr) || (runCache[2] == nullptr) ||
	    (runCache[3] == nullptr)) {
		for (index = 0; index < GTA4L_EMMC_BLOCK_RUN_SLOTS; index++) {
			if (runCache[index] != nullptr) {
				IOFreeAligned(runCache[index],
				    GTA4L_EMMC_BLOCK_RUN_BYTES);
				runCache[index] = nullptr;
			}
		}
		if (verifyLock != nullptr) {
			IOLockFree(verifyLock);
			verifyLock = nullptr;
		}
		windowRole = false;
		windowOwner = nullptr;
		return false;
	}
#endif
	return true;
}

bool
Gta4lEmmcBlock::startWindow(IOService *provider)
{
	if (!windowRole || (windowOwner == nullptr) ||
	    (capacityBlocks == 0u) || (provider == nullptr)) {
		return false;
	}
#ifdef GTA4L_EMMC_BLOCK_HOST_TEST
	if (gta4l_test_windows_start_hook != nullptr) {
		if (gta4l_test_windows_start_hook(this, windowLabel) == 0) {
			return false;
		}
	}
#endif
	if (!setProperty(kIOMaximumBlockCountReadKey,
	    (unsigned long long)GTA4L_EMMC_BLOCK_MAX_BLOCKS, 32) ||
	    !setProperty(kIOMaximumByteCountReadKey,
	    (unsigned long long)GTA4L_EMMC_BLOCK_MAX_BYTES, 32) ||
	    !setProperty(kIOMaximumSegmentCountReadKey,
	    (unsigned long long)GTA4L_EMMC_BLOCK_VERIFY_SEGMENTS, 32)) {
		return false;
	}
	if (!IOBlockStorageDevice::start(provider)) {
		return false;
	}
	online = true;
	registerService();
	return true;
}

bool
Gta4lEmmcBlock::waitWindowMedia(Gta4lEmmcBlock *window,
    uint8_t uuid[GTA4L_EMMC_BLOCK_WINDOWS_UUID_BYTES], uint32_t waitMs,
    uint32_t *diag, uint32_t *polls, uint32_t *elapsedMs)
{
	uint32_t waited = 0;
	uint32_t count = 0;
	uint32_t seen = 0;
	const char *expected;

	if ((window == nullptr) || (uuid == nullptr)) {
		if (diag != nullptr) {
			*diag = 0u;
		}
		if (polls != nullptr) {
			*polls = 0u;
		}
		if (elapsedMs != nullptr) {
			*elapsedMs = 0u;
		}
		return false;
	}
	expected = gta4l_windows_expected_uuid(window->windowLabel);
	if (expected == nullptr) {
		if (diag != nullptr) {
			*diag = 0u;
		}
		if (polls != nullptr) {
			*polls = 0u;
		}
		if (elapsedMs != nullptr) {
			*elapsedMs = 0u;
		}
		return false;
	}
	while (true) {
		uint32_t one = 0;

		count++;
#ifdef GTA4L_EMMC_BLOCK_HOST_TEST
		if (gta4l_test_windows_media_hook != nullptr) {
			gta4l_test_windows_media_hook(window,
			    window->windowLabel);
		}
#endif
		if (gta4l_emmc_block_windows_volume(window, expected,
		    uuid, &one)) {
			seen |= one |
			    GTA4L_EMMC_BLOCK_WINDOWS_DIAG_ACCEPT;
			if (diag != nullptr) {
				*diag = seen;
			}
			if (polls != nullptr) {
				*polls = count;
			}
			if (elapsedMs != nullptr) {
				*elapsedMs = waited;
			}
			return true;
		}
		seen |= one;
		if (waited >= waitMs) {
			if (diag != nullptr) {
				*diag = seen;
			}
			if (polls != nullptr) {
				*polls = count;
			}
			if (elapsedMs != nullptr) {
				*elapsedMs = waited;
			}
			return false;
		}
		IOSleep(GTA4L_EMMC_BLOCK_WINDOWS_MEDIA_POLL_MS);
		waited += GTA4L_EMMC_BLOCK_WINDOWS_MEDIA_POLL_MS;
	}
}

void
Gta4lEmmcBlock::stop(IOService *provider)
{
	logStopNow();
#if defined(XNU_NATIVE_RAM_BLOCK) && XNU_NATIVE_RAM_BLOCK
	if (gta4l_store_owner == this) {
		gta4l_store_owner = nullptr;
	}
#endif
	if (windowRole) {
		online = false;
		IOBlockStorageDevice::stop(provider);
		return;
	}
	if (gate != nullptr) {
		IOLockLock(gate);
		online = false;
		reportCancel = true;
		IOLockUnlock(gate);
	} else {
		reportCancel = true;
	}
	IOBlockStorageDevice::stop(provider);
}

void
Gta4lEmmcBlock::free()
{
	logStopNow();
#if defined(XNU_NATIVE_RAM_BLOCK) && XNU_NATIVE_RAM_BLOCK
	if (gta4l_store_owner == this) {
		gta4l_store_owner = nullptr;
	}
#endif
	windowOwner = nullptr;
	windowRole = false;
	if (logLock != nullptr) {
		IOLockFree(logLock);
		logLock = nullptr;
	}
	if (logBlock != nullptr) {
		IOFreeAligned(logBlock, GTA4L_LOG_BLOCK_BYTES);
		logBlock = nullptr;
	}
	for (uint32_t slot = 0; slot < GTA4L_EMMC_BLOCK_RUN_SLOTS; slot++) {
		if (runCache[slot] != nullptr) {
			IOFreeAligned(runCache[slot],
			    GTA4L_EMMC_BLOCK_RUN_BYTES);
			runCache[slot] = nullptr;
		}
	}
	if (verifyLock != nullptr) {
		IOLockFree(verifyLock);
		verifyLock = nullptr;
	}
	if (partreadBuffer != nullptr) {
		IOFreeAligned(partreadBuffer,
		    GTA4L_EMMC_BLOCK_PARTREAD_MAX_BYTES);
		partreadBuffer = nullptr;
	}
	if (deblockBuffer != nullptr) {
		IOFreeAligned(deblockBuffer,
		    GTA4L_EMMC_BLOCK_DEBLOCK_MAX_BYTES);
		deblockBuffer = nullptr;
	}
	if (breakupBuffer != nullptr) {
		IOFreeAligned(breakupBuffer,
		    GTA4L_EMMC_BLOCK_BREAKUP_MAX_BYTES);
		breakupBuffer = nullptr;
	}
	if (sweepBuffer != nullptr) {
		IOFreeAligned(sweepBuffer,
		    GTA4L_EMMC_BLOCK_SWEEP_MAX_BYTES);
		sweepBuffer = nullptr;
	}
	if (sweepReference != nullptr) {
		IOFreeAligned(sweepReference,
		    GTA4L_EMMC_BLOCK_SWEEP_MAX_BYTES);
		sweepReference = nullptr;
	}
	if (widthObserved != nullptr) {
		IOFreeAligned(widthObserved,
		    GTA4L_EMMC_BLOCK_WIDTH_CASE_BYTES);
		widthObserved = nullptr;
	}
	if (widthReference != nullptr) {
		IOFreeAligned(widthReference,
		    GTA4L_EMMC_BLOCK_WIDTH_CASE_BYTES);
		widthReference = nullptr;
	}
	if (widthholdObserved != nullptr) {
		IOFreeContiguous(widthholdObserved,
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BYTES);
		widthholdObserved = nullptr;
	}
	if (speedWindow != nullptr) {
		IOFreeContiguous(speedWindow,
		    GTA4L_EMMC_BLOCK_SPEED_WINDOW_BYTES);
		speedWindow = nullptr;
	}
	if (widthholdReference != nullptr) {
		IOFreeContiguous(widthholdReference,
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BYTES);
		widthholdReference = nullptr;
	}
	if (bulkReference != nullptr) {
		IOFreeContiguous(bulkReference,
		    GTA4L_EMMC_BLOCK_BULK_WINDOW_BYTES);
		bulkReference = nullptr;
	}
	if (bulkClient != nullptr) {
		bulkClient->release();
		bulkClient = nullptr;
	}
	dmaRelease();
	if (partmapDma != nullptr) {
		IOFreeAligned(partmapDma,
		    GTA4L_EMMC_BLOCK_PARTMAP_DMA_BYTES);
		partmapDma = nullptr;
	}
	if (chunk != nullptr) {
		IOFreeAligned(chunk, GTA4L_EMMC_BLOCK_CHUNK_BYTES);
		chunk = nullptr;
	}
	if (partmapScratch != nullptr) {
		IOFree(partmapScratch, sizeof(*partmapScratch));
		partmapScratch = nullptr;
	}
	if (watchdogReport != nullptr) {
		IOFree(watchdogReport, sizeof(*watchdogReport));
		watchdogReport = nullptr;
	}
	if (reportBuffer != nullptr) {
		IOFree(reportBuffer, 2u * GTA4L_EMMC_BLOCK_REPORT_BYTES);
		reportBuffer = nullptr;
		watchdogBuffer = nullptr;
	}
	if (reportLock != nullptr) {
		IOLockFree(reportLock);
		reportLock = nullptr;
	}
	if (gate != nullptr) {
		IOLockFree(gate);
		gate = nullptr;
	}
	IOBlockStorageDevice::free();
}

IOReturn
Gta4lEmmcBlock::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 blockNumber,
    UInt64 nblks, IOStorageAttributes *attributes,
    IOStorageCompletion *completion)
{
	enum gta4l_emmc_block_request_result check;
	enum gta4l_emmc_block_direction direction;
	struct gta4l_emmc_block_counters countersBefore;
	struct gta4l_emmc_block_counters countersAfter;
	uint64_t completed = 0;
	uint64_t busStartTicks = 0;
	int result;
	IOReturn status;
	bool wentOffline = false;
	bool consumeAttributed = false;
	bool widthholdAttributed = false;
	bool bulkAttributed = false;

	(void)attributes;
	if ((buffer == nullptr) || (completion == nullptr) ||
	    (completion->action == nullptr)) {
		return kIOReturnBadArgument;
	}
	if (nblks == 0) {
		return kIOReturnBadArgument;
	}
	if (windowRole) {
		if (windowOwner == nullptr) {
			return kIOReturnNotReady;
		}
		if (buffer->getDirection() == kIODirectionOut) {
			return kIOReturnNotWritable;
		}
		if (buffer->getDirection() != kIODirectionIn) {
			return kIOReturnBadArgument;
		}
		if (!online) {
			completion->action(completion->target,
			    completion->parameter, kIOReturnNoMedia, 0);
			return kIOReturnSuccess;
		}
		if ((blockNumber >= (UInt64)capacityBlocks) ||
		    (nblks > (UInt64)capacityBlocks - blockNumber)) {
			return kIOReturnBadArgument;
		}
		if (nblks > GTA4L_EMMC_BLOCK_MAX_BLOCKS) {
			return kIOReturnMessageTooLarge;
		}
		if ((UInt64)buffer->getLength() <
		    nblks * GTA4L_EMMC_BLOCK_BYTES) {
			return kIOReturnBadArgument;
		}
		gta4l_window_parent(windowLabel, windowBaseBlock + blockNumber,
		    (uint32_t)nblks, 0, 0);
#ifdef GTA4L_EMMC_BLOCK_HOST_TEST
		if (gta4l_test_windows_read_hook != nullptr) {
			gta4l_test_windows_read_hook(this,
			    windowBaseBlock + blockNumber, nblks);
		}
#endif
#if GTA4L_EMMC_BLOCK_VERIFY_BUILT
		{
			IOReturn verifyStatus = kIOReturnSuccess;
			UInt64 verifyActual = 0;

			if (verifiedWindowRead(buffer, blockNumber, nblks,
			    &verifyStatus, &verifyActual)) {
				gta4l_window_parent(windowLabel,
				    windowBaseBlock + blockNumber,
				    (uint32_t)nblks, 1,
				    (verifyStatus != kIOReturnSuccess) ||
				    (verifyActual != nblks *
				    GTA4L_EMMC_BLOCK_BYTES));
				completion->action(completion->target,
				    completion->parameter, verifyStatus,
				    verifyActual);
				return kIOReturnSuccess;
			}
			if (verifyMode || rootMode ||
			    ((windowOwner != nullptr) &&
			    (windowOwner->verifyMode ||
			    windowOwner->rootMode))) {
				completion->action(completion->target,
				    completion->parameter,
				    kIOReturnNotPermitted, 0);
				return kIOReturnSuccess;
			}
		}
#endif
		return windowOwner->doAsyncReadWrite(buffer,
		    windowBaseBlock + blockNumber, nblks, attributes,
		    completion);
	}
	breakupObserve(buffer, blockNumber, nblks);
	sweepObserve(buffer, blockNumber, nblks);
	consumeAttributed = consumeObserve(buffer, blockNumber, nblks);
	widthholdAttributed = widthholdObserve(buffer, blockNumber, nblks);
	bulkAttributed = bulkObserve(buffer, blockNumber, nblks);
	if (blockNumber >= (UInt64)capacityBlocks) {
		return kIOReturnBadArgument;
	}
	if (nblks > (UInt64)capacityBlocks - blockNumber) {
		return kIOReturnBadArgument;
	}
	if (nblks > GTA4L_EMMC_BLOCK_MAX_BLOCKS) {
		return kIOReturnMessageTooLarge;
	}
	if ((UInt64)buffer->getLength() <
	    nblks * GTA4L_EMMC_BLOCK_BYTES) {
		return kIOReturnBadArgument;
	}
	if (buffer->getDirection() == kIODirectionOut) {
		return kIOReturnNotWritable;
	}
	if (buffer->getDirection() != kIODirectionIn) {
		return kIOReturnBadArgument;
	}
#ifdef GTA4L_EMMC_BLOCK_HOST_TEST
	if (gta4l_test_owner_read_hook != nullptr) {
		return gta4l_test_owner_read_hook(this, buffer, blockNumber,
		    nblks, completion);
	}
#endif
	if (gate == nullptr) {
		return kIOReturnNotReady;
	}

	check = gta4l_emmc_block_request_check(capacityBlocks, blockNumber,
	    nblks, (uint64_t)buffer->getLength(),
	    GTA4L_EMMC_BLOCK_DIRECTION_READ, online ? 1 : 0);
	if (check == GTA4L_EMMC_BLOCK_REQUEST_NOT_WRITABLE) {
		return kIOReturnNotWritable;
	}
	if (check == GTA4L_EMMC_BLOCK_REQUEST_TOO_LARGE) {
		return kIOReturnMessageTooLarge;
	}
	if (check == GTA4L_EMMC_BLOCK_REQUEST_BAD_ARGUMENT) {
		return kIOReturnBadArgument;
	}

	IOLockLock(gate);
	if (!online) {
		IOLockUnlock(gate);
		completion->action(completion->target, completion->parameter,
		    kIOReturnNoMedia, 0);
		return kIOReturnSuccess;
	}
	requestBuffer = buffer;
	if (qualCapture.pending &&
	    (blockNumber == qualCapture.block) &&
	    ((uint32_t)nblks == qualCapture.nblks) &&
	    ((uint64_t)buffer->getLength() == qualCapture.bytes)) {
		if (qualCapture.active || qualCapture.captured) {
			/* A second request with the controlled identity
			 * arrived while the qualification window was
			 * open: attribution is ambiguous. */
			qualCapture.ambiguous = true;
		} else {
			qualCapture.active = true;
			qualCapture.copied = 0;
			qualCapture.matches = 0;
			qualCapture.mismatch_valid = 0;
			qualCapture.mismatch_offset = 0;
			qualCapture.cmd17 = 0;
			qualCapture.cmd18 = 0;
			qualCapture.cmd18_blocks = 0;
			qualCapture.stops = 0;
			qualCapture.stop_failures = 0;
			qualCapture.last_stop_result = 0;
		}
	}
	direction = GTA4L_EMMC_BLOCK_READ;
	countersBefore = block.counters;
	if ((widthholdAttributed || bulkAttributed) && speedTimingActive) {
		busStartTicks = gta4l_emmc_platform_counter();
	}
	result = gta4l_emmc_block_read(&block, blockNumber, (uint32_t)nblks,
	    (uint64_t)buffer->getLength(), direction, &completed);
	if ((widthholdAttributed || bulkAttributed) && speedTimingActive) {
		speedBusTicks += gta4l_emmc_platform_counter() - busStartTicks;
	}
	countersAfter = block.counters;
	if (qualCapture.active) {
		qualCapture.result = result;
		qualCapture.completed = (completed > 0xffffffffu) ?
		    0xffffffffu : (uint32_t)completed;
		qualCapture.captured = true;
		qualCapture.active = false;
	}
	requestBuffer = nullptr;
	if (result != GTA4L_EMMC_BLOCK_OK) {
		online = false;
		wentOffline = true;
	}
	IOLockUnlock(gate);

	if (consumeAttributed &&
	    (result == GTA4L_EMMC_BLOCK_OK)) {
		IOLockLock(reportLock);
		if ((countersAfter.cmd18_chunks ==
		    countersBefore.cmd18_chunks + 1u) &&
		    (countersAfter.cmd18_blocks ==
		    countersBefore.cmd18_blocks +
		    GTA4L_EMMC_BLOCK_CONSUME_CASE_BLOCKS) &&
		    (countersAfter.stop_attempts ==
		    countersBefore.stop_attempts + 1u) &&
		    (countersAfter.stop_failures ==
		    countersBefore.stop_failures)) {
			consumeCreditedC18++;
			consumeCreditedC18b +=
			    GTA4L_EMMC_BLOCK_CONSUME_CASE_BLOCKS;
			consumeCreditedStops++;
		} else {
			consumeObservedOrder = 1;
		}
		IOLockUnlock(reportLock);
	}

	if (widthholdAttributed) {
		IOLockLock(reportLock);
		if (countersAfter.stop_failures >
		    countersBefore.stop_failures) {
			widthholdStopFailures +=
			    (uint32_t)(countersAfter.stop_failures -
			    countersBefore.stop_failures);
		}
		if ((result == GTA4L_EMMC_BLOCK_OK) &&
		    (countersAfter.cmd18_chunks ==
		    countersBefore.cmd18_chunks + 1u) &&
		    (countersAfter.cmd18_blocks ==
		    countersBefore.cmd18_blocks +
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BLOCKS) &&
		    (countersAfter.stop_attempts ==
		    countersBefore.stop_attempts + 1u) &&
		    (countersAfter.stop_failures ==
		    countersBefore.stop_failures)) {
			widthholdCreditedC18++;
			widthholdCreditedC18b +=
			    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BLOCKS;
			widthholdCreditedStops++;
		} else if (result == GTA4L_EMMC_BLOCK_OK) {
			widthholdObservedOrder = 1;
		}
		IOLockUnlock(reportLock);
	}

	switch (result) {
	case GTA4L_EMMC_BLOCK_OK:
		status = kIOReturnSuccess;
		break;
	case GTA4L_EMMC_BLOCK_NOT_WRITABLE:
		status = kIOReturnNotWritable;
		break;
	case GTA4L_EMMC_BLOCK_NO_MEDIA:
		status = kIOReturnNoMedia;
		break;
	case GTA4L_EMMC_BLOCK_TOO_LARGE:
		status = kIOReturnMessageTooLarge;
		break;
	case GTA4L_EMMC_BLOCK_SHORT_COPY:
		status = kIOReturnNoMemory;
		break;
	case GTA4L_EMMC_BLOCK_IO_ERROR:
		status = kIOReturnIOError;
		break;
	default:
		status = kIOReturnBadArgument;
		break;
	}
	completion->action(completion->target, completion->parameter, status,
	    completed);
	if (wentOffline) {
		if (widthpubMode || speedMode || bulkMode || windowsMode) {
			/* The report thread owns the terminal decommission.
			 * Share its one-shot latch so a failed case read does
			 * not notify clients twice. */
			notifyOfflineOnce();
		} else {
			messageClients(kIOMessageMediaStateHasChanged,
			    (void *)(uintptr_t)kIOMediaStateOffline);
		}
	}
	return kIOReturnSuccess;
}

IOReturn
Gta4lEmmcBlock::doEjectMedia()
{
	return kIOReturnUnsupported;
}

IOReturn
Gta4lEmmcBlock::doFormatMedia(UInt64 byteCapacity)
{
	(void)byteCapacity;
	return kIOReturnUnsupported;
}

UInt32
Gta4lEmmcBlock::doGetFormatCapacities(UInt64 *capacities,
    UInt32 capacitiesMaxCount) const
{
	(void)capacities;
	(void)capacitiesMaxCount;
	return 0;
}

char *
Gta4lEmmcBlock::getVendorString()
{
	return const_cast<char *>("UniXNU");
}

char *
Gta4lEmmcBlock::getProductString()
{
	return const_cast<char *>("gta4l eMMC (read-only)");
}

char *
Gta4lEmmcBlock::getRevisionString()
{
	return const_cast<char *>("1.0");
}

char *
Gta4lEmmcBlock::getAdditionalDeviceInfoString()
{
	return const_cast<char *>("read-only bring-up; no DMA/CQE/ICE");
}

IOReturn
Gta4lEmmcBlock::reportBlockSize(UInt64 *blockSize)
{
	if (blockSize == nullptr) {
		return kIOReturnBadArgument;
	}
	*blockSize = GTA4L_EMMC_BLOCK_BYTES;
	return kIOReturnSuccess;
}

IOReturn
Gta4lEmmcBlock::reportEjectability(bool *isEjectable)
{
	if (isEjectable == nullptr) {
		return kIOReturnBadArgument;
	}
	*isEjectable = false;
	return kIOReturnSuccess;
}

IOReturn
Gta4lEmmcBlock::reportMaxValidBlock(UInt64 *maxBlock)
{
	if (maxBlock == nullptr) {
		return kIOReturnBadArgument;
	}
	*maxBlock = (capacityBlocks == 0) ? 0 : capacityBlocks - 1u;
	return kIOReturnSuccess;
}

IOReturn
Gta4lEmmcBlock::reportMediaState(bool *mediaPresent, bool *changedState)
{
	if (mediaPresent == nullptr) {
		return kIOReturnBadArgument;
	}
	*mediaPresent = online;
	if (changedState != nullptr) {
		*changedState = false;
	}
	return kIOReturnSuccess;
}

IOReturn
Gta4lEmmcBlock::reportRemovability(bool *isRemovable)
{
	if (isRemovable == nullptr) {
		return kIOReturnBadArgument;
	}
	*isRemovable = false;
	return kIOReturnSuccess;
}

IOReturn
Gta4lEmmcBlock::reportWriteProtection(bool *isWriteProtected)
{
	if (isWriteProtected == nullptr) {
		return kIOReturnBadArgument;
	}
	*isWriteProtected = true;
	return kIOReturnSuccess;
}

IOReturn
Gta4lEmmcBlock::doSynchronizeCache()
{
	if (!online) {
		return kIOReturnNotReady;
	}
	return kIOReturnSuccess;
}

IOReturn
Gta4lEmmcBlock::getWriteCacheState(bool *enabled)
{
	if (enabled == nullptr) {
		return kIOReturnBadArgument;
	}
	*enabled = false;
	return kIOReturnSuccess;
}

IOReturn
Gta4lEmmcBlock::setWriteCacheState(bool enabled)
{
	(void)enabled;
	return kIOReturnUnsupported;
}

IOReturn
Gta4lEmmcBlock::doUnmap(IOBlockStorageDeviceExtent *extents,
    UInt32 extentsCount, IOStorageUnmapOptions options)
{
	(void)extents;
	(void)extentsCount;
	(void)options;
	return kIOReturnUnsupported;
}

IOReturn
Gta4lEmmcBlock::doSynchronize(UInt64 blockNumber, UInt64 nblks,
    IOStorageSynchronizeOptions options)
{
	(void)blockNumber;
	(void)nblks;
	(void)options;
	return doSynchronizeCache();
}

IOReturn
Gta4lEmmcBlock::doGetProvisionStatus(UInt64 blockNumber, UInt64 nblks,
    UInt32 *extentsCount, IOBlockStorageProvisionDeviceExtent *extents,
    IOStorageGetProvisionStatusOptions options)
{
	(void)blockNumber;
	(void)nblks;
	(void)extentsCount;
	(void)extents;
	(void)options;
	return kIOReturnUnsupported;
}

bool
Gta4lEmmcBlock::claimTerminal()
{
	bool claimed = false;

	if (reportLock == nullptr) {
		return false;
	}
	IOLockLock(reportLock);
	if (!terminalClaimed) {
		terminalClaimed = true;
		claimed = true;
	}
	IOLockUnlock(reportLock);
	return claimed;
}

bool
Gta4lEmmcBlock::snapshotReport(struct gta4l_emmc_block_report *target,
    bool wait)
{
	bool locked;

	if (target == nullptr) {
		return false;
	}
	target->capacity_blocks = capacityBlocks;
	target->block_size = GTA4L_EMMC_BLOCK_BYTES;
	target->bytes = (uint64_t)capacityBlocks * GTA4L_EMMC_BLOCK_BYTES;
	target->bus_width = host.bus_width;
	target->timing = 0;
	target->clock_hz = GTA4L_EMMC_BLOCK_CLOCK_HZ;
	target->online = online ? 1u : 0u;
	target->write_protected = 1;
	target->mode = (chunkedMode) ? GTA4L_EMMC_BLOCK_MODE_REPORT_CHUNKED :
	    GTA4L_EMMC_BLOCK_MODE_REPORT;
	target->baseline_sum = baselineSum;
	if (wait) {
		IOLockLock(gate);
		locked = true;
	} else {
		locked = IOLockTryLock(gate);
	}
	if (locked) {
		target->requests = block.counters.requests;
		target->blocks = block.counters.blocks;
		target->failures = block.counters.failures;
		target->max_request_blocks =
		    block.counters.max_request_blocks;
		target->first_fail_valid =
		    block.counters.first_fail_valid;
		target->first_fail_block =
		    block.counters.first_fail_block;
		target->first_fail_error =
		    block.counters.first_fail_error;
		target->requested_blocks =
		    block.counters.requested_blocks;
		target->cmd17_reads = block.counters.cmd17_reads;
		target->cmd18_chunks = block.counters.cmd18_chunks;
		target->cmd18_blocks = block.counters.cmd18_blocks;
		target->chunk_failures = block.counters.chunk_failures;
		target->stop_attempts = block.counters.stop_attempts;
		target->stop_failures = block.counters.stop_failures;
		target->last_stop_result =
		    block.counters.last_stop_result;
		target->snapshot_locked = 1;
		IOLockUnlock(gate);
	} else {
		target->snapshot_locked = 0;
	}
	if (reportLock != nullptr) {
		/* Copy the observation state in one briefly held snapshot so
		 * the watchdog cannot observe a half-updated sample. */
		IOLockLock(reportLock);
		target->part_obs = report.part_obs;
		target->part_obs_samples = report.part_obs_samples;
		target->part_obs_first = report.part_obs_first;
		target->part_obs_first_ms = report.part_obs_first_ms;
		target->part_obs_first_nz = report.part_obs_first_nz;
		target->part_obs_first_nz_ms =
		    report.part_obs_first_nz_ms;
		target->part_obs_final = report.part_obs_final;
		target->part_obs_final_ms = report.part_obs_final_ms;
		target->part_obs_changes = report.part_obs_changes;
		target->part_obs_stable = report.part_obs_stable;
		target->part_obs_stable_ms = report.part_obs_stable_ms;
		target->part_obs_deadline_ms =
		    report.part_obs_deadline_ms;
		target->part_obs_timed_out = report.part_obs_timed_out;
		target->part_obs_none = report.part_obs_none;
		target->part_obs_error = report.part_obs_error;
		target->part_obs_slots = report.part_obs_slots;
		target->part_obs_reported = report.part_obs_reported;
		target->part_obs_complete = report.part_obs_complete;
		target->partmap = report.partmap;
		target->partmap_gpt = report.partmap_gpt;
		target->partmap_reason = report.partmap_reason;
		target->partmap_slots = report.partmap_slots;
		target->partmap_used = report.partmap_used;
		target->partmap_pmbr = report.partmap_pmbr;
		target->partmap_hdr = report.partmap_hdr;
		target->partmap_arr = report.partmap_arr;
		target->partmap_bak = report.partmap_bak;
		target->partmap_xcheck = report.partmap_xcheck;
		target->partmap_media = report.partmap_media;
		target->partmap_match = report.partmap_match;
		target->partmap_missing = report.partmap_missing;
		target->partmap_extra = report.partmap_extra;
		target->partmap_dup = report.partmap_dup;
		target->partmap_nested = report.partmap_nested;
		target->partmap_prop = report.partmap_prop;
		target->partmap_samples = report.partmap_samples;
		target->partmap_changes = report.partmap_changes;
		target->partmap_stable = report.partmap_stable;
		target->partmap_stable_ms = report.partmap_stable_ms;
		target->partmap_deadline_ms = report.partmap_deadline_ms;
		target->partmap_timed_out = report.partmap_timed_out;
		target->partmap_budget = report.partmap_budget;
		target->partmap_reads = report.partmap_reads;
		target->partmap_blocks = report.partmap_blocks;
		target->partmap_fails = report.partmap_fails;
		target->partmap_cancel = report.partmap_cancel;
		target->partmap_complete = report.partmap_complete;
		target->partmap_read_state = report.partmap_read_state;
		target->partmap_read_blocks = report.partmap_read_blocks;
		target->partmap_read_bytes = report.partmap_read_bytes;
		target->partmap_read_desc_len =
		    report.partmap_read_desc_len;
		target->partmap_read_desc_dir =
		    report.partmap_read_desc_dir;
		target->partmap_read_status = report.partmap_read_status;
		target->partmap_read_lba = report.partmap_read_lba;
		target->partmap_read_actual = report.partmap_read_actual;
		target->partread = report.partread;
		target->partread_cases = report.partread_cases;
		target->partread_passed = report.partread_passed;
		target->partread_failed = report.partread_failed;
		target->partread_reason = report.partread_reason;
		target->partread_complete = report.partread_complete;
		target->partread_reads = report.partread_reads;
		target->partread_blocks = report.partread_blocks;
		target->partread_bytes = report.partread_bytes;
		target->partread_fails = report.partread_fails;
		target->partread_cancel = report.partread_cancel;
		target->partread_budget = report.partread_budget;
		target->partread_media = report.partread_media;
		target->partread_part = report.partread_part;
		target->partread_capacity = report.partread_capacity;
		target->partread_last_index = report.partread_last_index;
		target->partread_last_target = report.partread_last_target;
		target->partread_last_blocks = report.partread_last_blocks;
		target->partread_last_offset = report.partread_last_offset;
		target->partread_last_ok = report.partread_last_ok;
		target->partread_last_status = report.partread_last_status;
		target->partread_last_actual = report.partread_last_actual;
		memcpy(target->partread_last_digest,
		    report.partread_last_digest,
		    sizeof(target->partread_last_digest));
		target->partread_fail_index = report.partread_fail_index;
		target->partread_fail_reason = report.partread_fail_reason;
		target->partread_fail_status = report.partread_fail_status;
		target->partread_fail_actual = report.partread_fail_actual;
		memcpy(target->partread_fail_digest,
		    report.partread_fail_digest,
		    sizeof(target->partread_fail_digest));
		target->deblock = report.deblock;
		target->deblock_cases = report.deblock_cases;
		target->deblock_passed = report.deblock_passed;
		target->deblock_failed = report.deblock_failed;
		target->deblock_reason = report.deblock_reason;
		target->deblock_complete = report.deblock_complete;
		target->deblock_reads = report.deblock_reads;
		target->deblock_bytes = report.deblock_bytes;
		target->deblock_span = report.deblock_span;
		target->deblock_blocks = report.deblock_blocks;
		target->deblock_fails = report.deblock_fails;
		target->deblock_cancel = report.deblock_cancel;
		target->deblock_budget = report.deblock_budget;
		target->deblock_media = report.deblock_media;
		target->deblock_part = report.deblock_part;
		target->deblock_segments = report.deblock_segments;
		target->deblock_capacity = report.deblock_capacity;
		target->deblock_last_index = report.deblock_last_index;
		target->deblock_last_target = report.deblock_last_target;
		target->deblock_last_start = report.deblock_last_start;
		target->deblock_last_length = report.deblock_last_length;
		target->deblock_last_span = report.deblock_last_span;
		target->deblock_last_status = report.deblock_last_status;
		target->deblock_last_actual = report.deblock_last_actual;
		memcpy(target->deblock_last_digest,
		    report.deblock_last_digest,
		    sizeof(target->deblock_last_digest));
		target->deblock_fail_index = report.deblock_fail_index;
		target->deblock_fail_reason = report.deblock_fail_reason;
		target->deblock_fail_status = report.deblock_fail_status;
		target->deblock_fail_actual = report.deblock_fail_actual;
		memcpy(target->deblock_fail_digest,
		    report.deblock_fail_digest,
		    sizeof(target->deblock_fail_digest));
		target->breakup = report.breakup;
		target->breakup_cases = report.breakup_cases;
		target->breakup_passed = report.breakup_passed;
		target->breakup_failed = report.breakup_failed;
		target->breakup_reason = report.breakup_reason;
		target->breakup_complete = report.breakup_complete;
		target->breakup_reads = report.breakup_reads;
		target->breakup_bytes = report.breakup_bytes;
		target->breakup_span = report.breakup_span;
		target->breakup_blocks = report.breakup_blocks;
		target->breakup_subrequests = report.breakup_subrequests;
		target->breakup_max = report.breakup_max;
		target->breakup_foreign = report.breakup_foreign;
		target->breakup_fails = report.breakup_fails;
		target->breakup_cancel = report.breakup_cancel;
		target->breakup_budget = report.breakup_budget;
		target->breakup_media = report.breakup_media;
		target->breakup_part = report.breakup_part;
		target->breakup_limit = report.breakup_limit;
		target->breakup_segments = report.breakup_segments;
		target->breakup_capacity = report.breakup_capacity;
		target->breakup_last_index = report.breakup_last_index;
		target->breakup_last_target = report.breakup_last_target;
		target->breakup_last_start = report.breakup_last_start;
		target->breakup_last_length = report.breakup_last_length;
		target->breakup_last_span = report.breakup_last_span;
		target->breakup_last_status = report.breakup_last_status;
		target->breakup_last_actual = report.breakup_last_actual;
		target->breakup_last_subrequests =
		    report.breakup_last_subrequests;
		target->breakup_last_blocks = report.breakup_last_blocks;
		target->breakup_last_max = report.breakup_last_max;
		memcpy(target->breakup_last_digest,
		    report.breakup_last_digest,
		    sizeof(target->breakup_last_digest));
		target->breakup_fail_index = report.breakup_fail_index;
		target->breakup_fail_reason = report.breakup_fail_reason;
		target->breakup_fail_status = report.breakup_fail_status;
		target->breakup_fail_actual = report.breakup_fail_actual;
		target->breakup_fail_target = report.breakup_fail_target;
		target->breakup_fail_start = report.breakup_fail_start;
		target->breakup_fail_length = report.breakup_fail_length;
		target->breakup_fail_span = report.breakup_fail_span;
		target->breakup_fail_subrequests =
		    report.breakup_fail_subrequests;
		target->breakup_fail_blocks = report.breakup_fail_blocks;
		target->breakup_fail_max = report.breakup_fail_max;
		memcpy(target->breakup_fail_digest,
		    report.breakup_fail_digest,
		    sizeof(target->breakup_fail_digest));
		target->sweep = report.sweep;
		target->sweep_cases = report.sweep_cases;
		target->sweep_passed = report.sweep_passed;
		target->sweep_failed = report.sweep_failed;
		target->sweep_reason = report.sweep_reason;
		target->sweep_complete = report.sweep_complete;
		target->sweep_reads = report.sweep_reads;
		target->sweep_bytes = report.sweep_bytes;
		target->sweep_span = report.sweep_span;
		target->sweep_blocks = report.sweep_blocks;
		target->sweep_subrequests = report.sweep_subrequests;
		target->sweep_max = report.sweep_max;
		target->sweep_foreign = report.sweep_foreign;
		target->sweep_fails = report.sweep_fails;
		target->sweep_cancel = report.sweep_cancel;
		target->sweep_budget = report.sweep_budget;
		target->sweep_media = report.sweep_media;
		target->sweep_part = report.sweep_part;
		target->sweep_refs = report.sweep_refs;
		target->sweep_refbytes = report.sweep_refbytes;
		target->sweep_anchor = report.sweep_anchor;
		target->sweep_mismatches = report.sweep_mismatches;
		target->sweep_limit = report.sweep_limit;
		target->sweep_segments = report.sweep_segments;
		target->sweep_capacity = report.sweep_capacity;
		target->sweep_last_index = report.sweep_last_index;
		target->sweep_last_target = report.sweep_last_target;
		target->sweep_last_start = report.sweep_last_start;
		target->sweep_last_length = report.sweep_last_length;
		target->sweep_last_span = report.sweep_last_span;
		target->sweep_last_status = report.sweep_last_status;
		target->sweep_last_actual = report.sweep_last_actual;
		target->sweep_last_subrequests =
		    report.sweep_last_subrequests;
		target->sweep_last_blocks = report.sweep_last_blocks;
		target->sweep_last_max = report.sweep_last_max;
		target->sweep_last_ref = report.sweep_last_ref;
		target->sweep_last_refbytes =
		    report.sweep_last_refbytes;
		target->sweep_last_refstatus =
		    report.sweep_last_refstatus;
		target->sweep_last_mvalid = report.sweep_last_mvalid;
		target->sweep_last_mismatch =
		    report.sweep_last_mismatch;
		memcpy(target->sweep_last_digest,
		    report.sweep_last_digest,
		    sizeof(target->sweep_last_digest));
		memcpy(target->sweep_last_refdigest,
		    report.sweep_last_refdigest,
		    sizeof(target->sweep_last_refdigest));
		target->sweep_fail_index = report.sweep_fail_index;
		target->sweep_fail_reason = report.sweep_fail_reason;
		target->sweep_fail_status = report.sweep_fail_status;
		target->sweep_fail_actual = report.sweep_fail_actual;
		target->sweep_fail_target = report.sweep_fail_target;
		target->sweep_fail_start = report.sweep_fail_start;
		target->sweep_fail_length = report.sweep_fail_length;
		target->sweep_fail_span = report.sweep_fail_span;
		target->sweep_fail_subrequests =
		    report.sweep_fail_subrequests;
		target->sweep_fail_blocks = report.sweep_fail_blocks;
		target->sweep_fail_max = report.sweep_fail_max;
		target->sweep_fail_ref = report.sweep_fail_ref;
		target->sweep_fail_refbytes =
		    report.sweep_fail_refbytes;
		target->sweep_fail_refstatus =
		    report.sweep_fail_refstatus;
		target->sweep_fail_mvalid = report.sweep_fail_mvalid;
		target->sweep_fail_mismatch =
		    report.sweep_fail_mismatch;
		memcpy(target->sweep_fail_digest,
		    report.sweep_fail_digest,
		    sizeof(target->sweep_fail_digest));
		memcpy(target->sweep_fail_refdigest,
		    report.sweep_fail_refdigest,
		    sizeof(target->sweep_fail_refdigest));
		target->consume = report.consume;
		target->consume_cases = report.consume_cases;
		target->consume_passed = report.consume_passed;
		target->consume_failed = report.consume_failed;
		target->consume_reason = report.consume_reason;
		target->consume_complete = report.consume_complete;
		target->consume_reads = report.consume_reads;
		target->consume_bytes = report.consume_bytes;
		target->consume_span = report.consume_span;
		target->consume_blocks = report.consume_blocks;
		target->consume_subrequests = report.consume_subrequests;
		target->consume_max = report.consume_max;
		target->consume_foreign = report.consume_foreign;
		target->consume_fails = report.consume_fails;
		target->consume_cancel = report.consume_cancel;
		target->consume_budget = report.consume_budget;
		target->consume_media = report.consume_media;
		target->consume_part = report.consume_part;
		target->consume_limit = report.consume_limit;
		target->consume_segments = report.consume_segments;
		target->consume_capacity = report.consume_capacity;
		target->consume_open = report.consume_open;
		target->consume_close = report.consume_close;
		target->consume_alloc = report.consume_alloc;
		target->consume_client = report.consume_client;
		target->consume_mismatch = report.consume_mismatch;
		target->consume_last_index = report.consume_last_index;
		target->consume_last_target = report.consume_last_target;
		target->consume_last_start = report.consume_last_start;
		target->consume_last_length = report.consume_last_length;
		target->consume_last_span = report.consume_last_span;
		target->consume_last_status = report.consume_last_status;
		target->consume_last_actual = report.consume_last_actual;
		target->consume_last_subrequests =
		    report.consume_last_subrequests;
		target->consume_last_blocks = report.consume_last_blocks;
		target->consume_last_max = report.consume_last_max;
		memcpy(target->consume_last_digest,
		    report.consume_last_digest,
		    sizeof(target->consume_last_digest));
		target->consume_fail_index = report.consume_fail_index;
		target->consume_fail_reason = report.consume_fail_reason;
		target->consume_fail_status = report.consume_fail_status;
		target->consume_fail_actual = report.consume_fail_actual;
		target->consume_fail_target = report.consume_fail_target;
		target->consume_fail_start = report.consume_fail_start;
		target->consume_fail_length = report.consume_fail_length;
		target->consume_fail_span = report.consume_fail_span;
		target->consume_fail_requested =
		    report.consume_fail_requested;
		target->consume_fail_completed =
		    report.consume_fail_completed;
		memcpy(target->consume_fail_digest,
		    report.consume_fail_digest,
		    sizeof(target->consume_fail_digest));
		target->width = report.width;
		target->width_cases = report.width_cases;
		target->width_passed = report.width_passed;
		target->width_failed = report.width_failed;
		target->width_reason = report.width_reason;
		target->width_complete = report.width_complete;
		target->width_switch = report.width_switch;
		target->width_verified = report.width_verified;
		target->width_hb = report.width_hb;
		target->width_ha = report.width_ha;
		target->width_rb = report.width_rb;
		target->width_cmd6 = report.width_cmd6;
		target->width_revert = report.width_revert;
		target->width_rverified = report.width_rverified;
		target->width_rhb = report.width_rhb;
		target->width_rha = report.width_rha;
		target->width_rcmd6 = report.width_rcmd6;
		target->width_reads = report.width_reads;
		target->width_bytes = report.width_bytes;
		target->width_blocks = report.width_blocks;
		target->width_subrequests = report.width_subrequests;
		target->width_max = report.width_max;
		target->width_match = report.width_match;
		target->width_mismatch = report.width_mismatch;
		target->width_fails = report.width_fails;
		target->width_cancel = report.width_cancel;
		target->width_budget = report.width_budget;
		target->width_limit = report.width_limit;
		target->width_segments = report.width_segments;
		target->width_capacity = report.width_capacity;
		target->width_last_index = report.width_last_index;
		target->width_last_lba = report.width_last_lba;
		target->width_last_start = report.width_last_start;
		target->width_last_length = report.width_last_length;
		target->width_last_span = report.width_last_span;
		target->width_last_status = report.width_last_status;
		target->width_last_actual = report.width_last_actual;
		target->width_last_subrequests =
		    report.width_last_subrequests;
		target->width_last_blocks = report.width_last_blocks;
		target->width_last_max = report.width_last_max;
		memcpy(target->width_last_digest,
		    report.width_last_digest,
		    sizeof(target->width_last_digest));
		memcpy(target->width_last_predigest,
		    report.width_last_predigest,
		    sizeof(target->width_last_predigest));
		target->width_last_match = report.width_last_match;
		target->width_fail_stage = report.width_fail_stage;
		target->width_fail_status = report.width_fail_status;
		target->width_fail_actual = report.width_fail_actual;
		memcpy(target->width_fail_digest,
		    report.width_fail_digest,
		    sizeof(target->width_fail_digest));
		target->speed = report.speed;
		target->speed_hs = report.speed_hs;
		target->speed_hsrb = report.speed_hsrb;
		target->speed_hsa = report.speed_hsa;
		target->speed_rcg = report.speed_rcg;
		target->speed_hispd = report.speed_hispd;
		target->speed_wtry = report.speed_wtry;
		target->speed_wfall = report.speed_wfall;
		target->speed_wroll = report.speed_wroll;
		target->speed_wid = report.speed_wid;
		target->speed_verified = report.speed_verified;
		target->speed_hb = report.speed_hb;
		target->speed_ha = report.speed_ha;
		target->speed_cmd6 = report.speed_cmd6;
		target->speed_base = report.speed_base;
		target->speed_revert = report.speed_revert;
		target->speed_rverified = report.speed_rverified;
		target->speed_rhb = report.speed_rhb;
		target->speed_rha = report.speed_rha;
		target->speed_rcmd6 = report.speed_rcmd6;
		target->speed_rstatus = report.speed_rstatus;
		target->speed_hsrevert = report.speed_hsrevert;
		target->speed_hsverified = report.speed_hsverified;
		target->speed_rhsb = report.speed_rhsb;
		target->speed_rhs = report.speed_rhs;
		target->speed_rclk = report.speed_rclk;
		target->speed_fail_stage = report.speed_fail_stage;
		target->speed_fail_status = report.speed_fail_status;
		target->speed_bytes1 = report.speed_bytes1;
		target->speed_ticks1 = report.speed_ticks1;
		target->speed_hz = report.speed_hz;
		memcpy(target->speed_dig1, report.speed_dig1,
		    sizeof(target->speed_dig1));
		target->speed_bytes2 = report.speed_bytes2;
		target->speed_ticks2 = report.speed_ticks2;
		memcpy(target->speed_dig2, report.speed_dig2,
		    sizeof(target->speed_dig2));
		target->speed_req = report.speed_req;
		target->speed_fails = report.speed_fails;
		target->speed_cancel = report.speed_cancel;
		target->speed_budget = report.speed_budget;
		target->speed_partial = report.speed_partial;
		target->speed_pub = report.speed_pub;
		target->speed_partdiag = report.speed_partdiag;
		target->speed_limit = report.speed_limit;
		target->speed_segments = report.speed_segments;
		target->speed_capacity = report.speed_capacity;
		target->speedio_req = report.speedio_req;
		target->speedio_blk = report.speedio_blk;
		target->speedio_inh = report.speedio_inh;
		target->speedio_cmd = report.speedio_cmd;
		target->speedio_dat = report.speedio_dat;
		target->speedio_stop = report.speedio_stop;
		target->speedio_core = report.speedio_core;
		target->speedio_bus = report.speedio_bus;
		target->speedio_io = report.speedio_io;
		target->speedio_win = report.speedio_win;
		target->bulk = report.bulk;
		target->bulk_region = report.bulk_region;
		target->bulk_chunks = report.bulk_chunks;
		target->bulk_bytes = report.bulk_bytes;
		target->bulk_windows = report.bulk_windows;
		target->bulk_wpass = report.bulk_wpass;
		target->bulk_wfail = report.bulk_wfail;
		target->bulk_woffset = report.bulk_woffset;
		target->bulk_seed = report.bulk_seed;
		target->bulk_fail_stage = report.bulk_fail_stage;
		target->bulk_fail_status = report.bulk_fail_status;
		target->bulk_cancel = report.bulk_cancel;
		target->bulk_budget = report.bulk_budget;
		target->bulk_ticks = report.bulk_ticks;
		target->bulk_hz = report.bulk_hz;
		memcpy(target->bulk_digest, report.bulk_digest,
		    sizeof(target->bulk_digest));
		target->live = report.live;
		target->live_mode = report.live_mode;
		target->live_held = report.live_held;
		target->live_degraded = report.live_degraded;
		target->live_online = report.live_online;
		target->live_errors = report.live_errors;
		target->live_recoveries = report.live_recoveries;
		target->live_notified = report.live_notified;
		target->live_bytes = report.live_bytes;
		memcpy(target->live_digest, report.live_digest,
		    sizeof(target->live_digest));
		target->live_idle_ms = report.live_idle_ms;
		target->live_reread = report.live_reread;
		memcpy(target->live_reread_digest,
		    report.live_reread_digest,
		    sizeof(target->live_reread_digest));
		target->live_revert = report.live_revert;
		target->live_rverified = report.live_rverified;
		target->live_rclk = report.live_rclk;
		target->live_budget = report.live_budget;
		target->live_fail_stage = report.live_fail_stage;
		target->live_fail_status = report.live_fail_status;
		target->live_fail_window = report.live_fail_window;
		target->live_fail_offset = report.live_fail_offset;
		target->bulkio_brr = report.bulkio_brr;
		target->bulkio_drain = report.bulkio_drain;
		target->bulkio_cal = report.bulkio_cal;
		target->bulkio_polls = report.bulkio_polls;
		target->bulkio_delays = report.bulkio_delays;
		target->bulkio_sha = report.bulkio_sha;
		target->bulkio_sha_provider = report.bulkio_sha_provider;
		target->bulkio_host_control = report.bulkio_host_control;
		target->bulkio_clock_control = report.bulkio_clock_control;
		target->bulkio_present = report.bulkio_present;
		target->bulkio_caps0 = report.bulkio_caps0;
		target->bulkio_caps1 = report.bulkio_caps1;
		target->bulkio_dll_config = report.bulkio_dll_config;
		target->bulkio_dll_status = report.bulkio_dll_status;
		target->bulkio_vendor_spec = report.bulkio_vendor_spec;
		target->bulkio_vendor_spec3 = report.bulkio_vendor_spec3;
		target->bulkio_rcg_cfg = report.bulkio_rcg_cfg;
		target->bulkio_rcg_m = report.bulkio_rcg_m;
		target->bulkio_rcg_n = report.bulkio_rcg_n;
		target->bulkio_rcg_d = report.bulkio_rcg_d;
		if (speedMode || bulkMode || windowsMode) {
			target->clock_hz = speedClockHz;
			target->timing = (speedClockHz ==
			    GTA4L_EMMC_BLOCK_SPEED_CLOCK_HZ) ? 1u : 0u;
		}
		target->widthhold = report.widthhold;
		target->widthpub = report.widthpub;
		target->widthpub_pub = report.widthpub_pub;
		target->widthhold_cases = report.widthhold_cases;
		target->widthhold_passed = report.widthhold_passed;
		target->widthhold_failed = report.widthhold_failed;
		target->widthhold_reason = report.widthhold_reason;
		target->widthhold_complete = report.widthhold_complete;
		target->widthhold_switch = report.widthhold_switch;
		target->widthhold_verified = report.widthhold_verified;
		target->widthhold_hb = report.widthhold_hb;
		target->widthhold_ha = report.widthhold_ha;
		target->widthhold_rb = report.widthhold_rb;
		target->widthhold_cmd6 = report.widthhold_cmd6;
		target->widthhold_refs = report.widthhold_refs;
		target->widthhold_refbytes = report.widthhold_refbytes;
		target->widthhold_refblocks = report.widthhold_refblocks;
		target->widthhold_refstatus = report.widthhold_refstatus;
		target->widthhold_refchunks = report.widthhold_refchunks;
		target->widthhold_refstops = report.widthhold_refstops;
		target->widthhold_refstopfail = report.widthhold_refstopfail;
		memcpy(target->widthhold_refdigest,
		    report.widthhold_refdigest,
		    sizeof(target->widthhold_refdigest));
		target->widthhold_reads = report.widthhold_reads;
		target->widthhold_bytes = report.widthhold_bytes;
		target->widthhold_blocks = report.widthhold_blocks;
		target->widthhold_subrequests =
		    report.widthhold_subrequests;
		target->widthhold_max = report.widthhold_max;
		target->widthhold_c18 = report.widthhold_c18;
		target->widthhold_stops = report.widthhold_stops;
		target->widthhold_stopfail = report.widthhold_stopfail;
		target->widthhold_match = report.widthhold_match;
		target->widthhold_mismatch = report.widthhold_mismatch;
		target->widthhold_fails = report.widthhold_fails;
		target->widthhold_foreign = report.widthhold_foreign;
		target->widthhold_cancel = report.widthhold_cancel;
		target->widthhold_budget = report.widthhold_budget;
		memcpy(target->widthhold_obsdigest,
		    report.widthhold_obsdigest,
		    sizeof(target->widthhold_obsdigest));
		target->widthhold_partbase = report.widthhold_partbase;
		target->widthhold_partsize = report.widthhold_partsize;
		target->widthhold_partro = report.widthhold_partro;
		target->widthhold_partdiag = report.widthhold_partdiag;
		target->widthhold_revert = report.widthhold_revert;
		target->widthhold_rverified = report.widthhold_rverified;
		target->widthhold_rhb = report.widthhold_rhb;
		target->widthhold_rha = report.widthhold_rha;
		target->widthhold_rcmd6 = report.widthhold_rcmd6;
		target->widthhold_rstatus = report.widthhold_rstatus;
		target->widthhold_limit = report.widthhold_limit;
		target->widthhold_segments = report.widthhold_segments;
		target->widthhold_capacity = report.widthhold_capacity;
		target->widthhold_last_index = report.widthhold_last_index;
		target->widthhold_last_lba = report.widthhold_last_lba;
		target->widthhold_last_start = report.widthhold_last_start;
		target->widthhold_last_length = report.widthhold_last_length;
		target->widthhold_last_span = report.widthhold_last_span;
		target->widthhold_last_actual = report.widthhold_last_actual;
		target->widthhold_last_status = report.widthhold_last_status;
		target->widthhold_last_subrequests =
		    report.widthhold_last_subrequests;
		target->widthhold_last_blocks = report.widthhold_last_blocks;
		target->widthhold_last_max = report.widthhold_last_max;
		memcpy(target->widthhold_last_digest,
		    report.widthhold_last_digest,
		    sizeof(target->widthhold_last_digest));
		memcpy(target->widthhold_last_predigest,
		    report.widthhold_last_predigest,
		    sizeof(target->widthhold_last_predigest));
		target->widthhold_last_match = report.widthhold_last_match;
		target->widthhold_fail_index = report.widthhold_fail_index;
		target->widthhold_fail_status = report.widthhold_fail_status;
		target->widthhold_fail_actual = report.widthhold_fail_actual;
		target->widthhold_fail_start = report.widthhold_fail_start;
		target->widthhold_fail_length = report.widthhold_fail_length;
		target->widthhold_fail_span = report.widthhold_fail_span;
		target->widthhold_fail_blocks = report.widthhold_fail_blocks;
		target->widthhold_fail_max = report.widthhold_fail_max;
		memcpy(target->widthhold_fail_digest,
		    report.widthhold_fail_digest,
		    sizeof(target->widthhold_fail_digest));
		target->windows = report.windows;
		target->windows_valid = report.windows_valid;
		target->windows_reason = report.windows_reason;
		target->windows_count = report.windows_count;
		target->windows_image_bytes = report.windows_image_bytes;
		memcpy(target->windows_manifest_digest,
		    report.windows_manifest_digest,
		    sizeof(target->windows_manifest_digest));
		memcpy(target->windows_entry, report.windows_entry,
		    sizeof(target->windows_entry));
		memcpy(target->windows_header_digest,
		    report.windows_header_digest,
		    sizeof(target->windows_header_digest));
		target->windows_apfs = report.windows_apfs;
		memcpy(target->windows_container_uuid,
		    report.windows_container_uuid,
		    sizeof(target->windows_container_uuid));
		memcpy(target->windows_volume_uuid,
		    report.windows_volume_uuid,
		    sizeof(target->windows_volume_uuid));
		memcpy(target->windows_system_volume_uuid,
		    report.windows_system_volume_uuid,
		    sizeof(target->windows_system_volume_uuid));
		IOLockUnlock(reportLock);
	}
	return locked;
}

void
Gta4lEmmcBlock::fillDriverReport()
{
	(void)snapshotReport(&report, true);
}

IOMedia *
Gta4lEmmcBlock::findWholeMedia()
{
	OSDictionary *matching;
	OSIterator *iterator;
	IOMedia *found = nullptr;

	matching = IOService::serviceMatching("IOMedia");
	if (matching == nullptr) {
		return nullptr;
	}
	iterator = IOService::getMatchingServices(matching);
	matching->release();
	if (iterator == nullptr) {
		return nullptr;
	}
	while (OSObject *object = iterator->getNextObject()) {
		IOService *service = OSDynamicCast(IOService, object);
		IOMedia *media = (service != nullptr) ?
		    static_cast<IOMedia *>(service) : nullptr;
		OSBoolean *whole;

		if (media == nullptr) {
			continue;
		}
		if (!ancestryContains(media)) {
			continue;
		}
		whole = OSDynamicCast(OSBoolean,
		    media->getProperty(kIOMediaWholeKey));
		if ((whole == nullptr) || !whole->getValue()) {
			continue;
		}
		found = media;
		found->retain();
		break;
	}
	iterator->release();
	return found;
}

uint32_t
Gta4lEmmcBlock::countPartitions()
{
	OSDictionary *matching;
	OSIterator *iterator;
	uint32_t count = 0;
	uint32_t reported = 0;

	matching = IOService::serviceMatching("IOMedia");
	if (matching == nullptr) {
		report.part_error = 15;
		return 0;
	}
	iterator = IOService::getMatchingServices(matching);
	matching->release();
	if (iterator == nullptr) {
		report.part_error = 15;
		return 0;
	}
	while (OSObject *object = iterator->getNextObject()) {
		IOService *service = OSDynamicCast(IOService, object);
		IOMedia *media = (service != nullptr) ?
		    static_cast<IOMedia *>(service) : nullptr;
		OSBoolean *whole;
		OSNumber *base;
		OSNumber *size;
		OSString *content;

		if (media == nullptr) {
			continue;
		}
		if (!ancestryContains(media)) {
			continue;
		}
		whole = OSDynamicCast(OSBoolean,
		    media->getProperty(kIOMediaWholeKey));
		if ((whole != nullptr) && whole->getValue()) {
			continue;
		}
		if (reported < GTA4L_EMMC_BLOCK_PART_REPORT) {
			base = OSDynamicCast(OSNumber,
			    media->getProperty(kIOMediaBaseKey));
			size = OSDynamicCast(OSNumber,
			    media->getProperty(kIOMediaSizeKey));
			content = OSDynamicCast(OSString,
			    media->getProperty(kIOMediaContentKey));
			report.part[reported].base = (base != nullptr) ?
			    base->unsigned64BitValue() : 0;
			report.part[reported].size = (size != nullptr) ?
			    size->unsigned64BitValue() : 0;
			copyContent(partContent[reported],
			    (content != nullptr) ? content->getCStringNoCopy() : nullptr);
			report.part[reported].content =
			    partContent[reported];
			reported++;
		}
		count++;
	}
	iterator->release();
	report.part_reported = reported;
	return count;
}

static bool
gta4l_emmc_block_text_equal(const char *left, const char *right)
{
	uint32_t index = 0;

	if ((left == nullptr) || (right == nullptr)) {
		return false;
	}
	while ((left[index] != 0) && (left[index] == right[index])) {
		index++;
	}
	return (left[index] == 0) && (right[index] == 0);
}

uint64_t
Gta4lEmmcBlock::partmapElapsedMs()
{
	uint64_t now = gta4l_emmc_platform_counter();
	uint64_t hz = gta4l_emmc_platform_counter_hz();
	uint64_t ticks_per_ms;

	if (hz == 0) {
		return 0;
	}
	ticks_per_ms = hz / 1000u;
	if (ticks_per_ms == 0) {
		ticks_per_ms = 1;
	}
	return (now - partmapReadStart) / ticks_per_ms;
}

uint32_t
Gta4lEmmcBlock::readPartmapSectors(IOMedia *media, uint64_t lba,
    uint32_t blocks, uint8_t *buffer)
{
	IOMemoryDescriptor *descriptor;
	uint8_t *destination = buffer;
	UInt64 actual = 0;
	UInt64 requested = (UInt64)blocks * GTA4L_EMMC_BLOCK_BYTES;
	IOReturn status;
	uint32_t state;

	if (reportCancel) {
		return GTA4L_EMMC_BLOCK_PARTMAP_REASON_CANCELLED;
	}
	if (partmapElapsedMs() >= GTA4L_EMMC_BLOCK_PARTMAP_READ_BUDGET_MS) {
		return GTA4L_EMMC_BLOCK_PARTMAP_REASON_BUDGET;
	}
	if ((partmapDma != nullptr) &&
	    (requested <= GTA4L_EMMC_BLOCK_PARTMAP_DMA_BYTES)) {
		destination = partmapDma;
	}
	descriptor = IOMemoryDescriptor::withAddress(destination,
	    requested, kIODirectionIn);
	if (descriptor == nullptr) {
		return GTA4L_EMMC_BLOCK_PARTMAP_REASON_MEDIA;
	}
	IOLockLock(reportLock);
	state = report.partmap_read_state;
	if ((state != GTA4L_EMMC_BLOCK_PARTMAP_READ_ERROR) &&
	    (state != GTA4L_EMMC_BLOCK_PARTMAP_READ_SHORT)) {
		report.partmap_read_state =
		    GTA4L_EMMC_BLOCK_PARTMAP_READ_FLIGHT;
		report.partmap_read_lba = lba;
		report.partmap_read_blocks = blocks;
		report.partmap_read_bytes = (uint32_t)requested;
		report.partmap_read_desc_len =
		    (uint32_t)descriptor->getLength();
		report.partmap_read_desc_dir =
		    (uint32_t)descriptor->getDirection();
		report.partmap_read_status = 0;
		report.partmap_read_actual = 0;
	}
	IOLockUnlock(reportLock);
	status = media->read(this,
	    lba * GTA4L_EMMC_BLOCK_BYTES, descriptor, nullptr, &actual);
	descriptor->release();
	IOLockLock(reportLock);
	report.partmap_reads++;
	report.partmap_blocks += blocks;
	state = report.partmap_read_state;
	if ((state == GTA4L_EMMC_BLOCK_PARTMAP_READ_FLIGHT) &&
	    (report.partmap_read_lba == lba) &&
	    (report.partmap_read_blocks == blocks)) {
		report.partmap_read_status = (int32_t)status;
		report.partmap_read_actual = (uint64_t)actual;
		if (status != kIOReturnSuccess) {
			report.partmap_read_state =
			    GTA4L_EMMC_BLOCK_PARTMAP_READ_ERROR;
		} else if (actual != requested) {
			report.partmap_read_state =
			    GTA4L_EMMC_BLOCK_PARTMAP_READ_SHORT;
		} else {
			report.partmap_read_state =
			    GTA4L_EMMC_BLOCK_PARTMAP_READ_FULL;
		}
	}
	IOLockUnlock(reportLock);
	if ((status == kIOReturnSuccess) && (actual == requested) &&
	    (destination != buffer)) {
		memcpy(buffer, destination, (size_t)requested);
	}
	if ((status != kIOReturnSuccess) || (actual != requested)) {
		return GTA4L_EMMC_BLOCK_PARTMAP_REASON_READ;
	}
	return 0;
}

void
Gta4lEmmcBlock::closePartmapWhole()
{
	if (partmapWholeOpen && (partmapWhole != nullptr)) {
		partmapWhole->close(this, 0);
		partmapWholeOpen = false;
	}
}

void
Gta4lEmmcBlock::releasePartmapMedia()
{
	closePartmapWhole();
	if (partmapScheme != nullptr) {
		partmapScheme->release();
		partmapScheme = nullptr;
	}
	if (partmapWhole != nullptr) {
		partmapWhole->release();
		partmapWhole = nullptr;
	}
}

void
Gta4lEmmcBlock::partmapPublishGpt()
{
	struct gta4l_emmc_block_gpt &partmapGpt = partmapScratch->gpt;

	IOLockLock(reportLock);
	report.partmap_slots = partmapGpt.slots;
	report.partmap_used = partmapGpt.used;
	report.partmap_pmbr = partmapGpt.pmbr;
	report.partmap_hdr = partmapGpt.hdr;
	report.partmap_arr = partmapGpt.arr;
	report.partmap_bak = partmapGpt.bak;
	report.partmap_xcheck = partmapGpt.xcheck;
	IOLockUnlock(reportLock);
}

void
Gta4lEmmcBlock::partmapReportFailure(uint32_t reason)
{
	IOLockLock(reportLock);
	report.partmap_reason = reason;
	report.partmap_complete = 0;
	if (reason == GTA4L_EMMC_BLOCK_PARTMAP_REASON_BUDGET) {
		report.partmap_budget = 1;
	}
	if (reason == GTA4L_EMMC_BLOCK_PARTMAP_REASON_READ) {
		report.partmap_fails = 1;
	}
	IOLockUnlock(reportLock);
	closePartmapWhole();
	releasePartmapMedia();
	panicWithReport();
}

void
Gta4lEmmcBlock::partmapReportCancel()
{
	IOLockLock(reportLock);
	report.partmap_cancel = 1;
	report.partmap_complete = 0;
	IOLockUnlock(reportLock);
	closePartmapWhole();
	releasePartmapMedia();
	reportDone = true;
}

void
Gta4lEmmcBlock::partmapHandleRead(uint32_t status)
{
	if (status == GTA4L_EMMC_BLOCK_PARTMAP_REASON_CANCELLED) {
		partmapReportCancel();
		return;
	}
	partmapReportFailure(status);
}

IOMedia *
Gta4lEmmcBlock::findExactWholeMedia(uint32_t *count)
{
	OSDictionary *matching;
	OSIterator *iterator;
	IOMedia *found = nullptr;

	if (count == nullptr) {
		return nullptr;
	}
	*count = 0;
	matching = IOService::serviceMatching("IOMedia");
	if (matching == nullptr) {
		return nullptr;
	}
	iterator = IOService::getMatchingServices(matching);
	matching->release();
	if (iterator == nullptr) {
		return nullptr;
	}
	while (OSObject *object = iterator->getNextObject()) {
		IOService *service = OSDynamicCast(IOService, object);
		IOMedia *media = (service != nullptr) ?
		    static_cast<IOMedia *>(service) : nullptr;
		OSBoolean *whole;
		OSObject *baseProperty;
		OSNumber *base;
		OSNumber *size;
		OSString *content;

		if ((media == nullptr) || !ancestryContains(media)) {
			continue;
		}
		whole = OSDynamicCast(OSBoolean,
		    media->getProperty(kIOMediaWholeKey));
		baseProperty = media->getProperty(kIOMediaBaseKey);
		base = OSDynamicCast(OSNumber, baseProperty);
		size = OSDynamicCast(OSNumber,
		    media->getProperty(kIOMediaSizeKey));
		content = OSDynamicCast(OSString,
		    media->getProperty(kIOMediaContentKey));
		if ((whole == nullptr) || !whole->getValue()) {
			continue;
		}
		/*
		 * The whole media created by IOBlockStorageDriver publishes no
		 * Base property; kIOMediaBaseKey is set only by partition
		 * schemes on partition media. An absent Base on a whole media
		 * is the implied zero. A present Base must still be a zero
		 * OSNumber, so a nonzero or wrong-typed property is rejected.
		 */
		if ((baseProperty != nullptr) &&
		    ((base == nullptr) || (base->unsigned64BitValue() != 0))) {
			continue;
		}
		if ((size == nullptr) || (size->unsigned64BitValue() !=
		    (uint64_t)capacityBlocks * GTA4L_EMMC_BLOCK_BYTES)) {
			continue;
		}
		if ((content == nullptr) ||
		    !gta4l_emmc_block_text_equal(
		    content->getCStringNoCopy(), "GUID_partition_scheme")) {
			continue;
		}
		(*count)++;
		if (found == nullptr) {
			found = media;
			found->retain();
		}
	}
	iterator->release();
	return found;
}

IOMedia *
Gta4lEmmcBlock::findPartitionMedia(uint64_t base, uint64_t size,
    uint32_t *count)
{
	OSDictionary *matching;
	OSIterator *iterator;
	IOMedia *found = nullptr;

	if (count == nullptr) {
		return nullptr;
	}
	*count = 0;
	matching = IOService::serviceMatching("IOMedia");
	if (matching == nullptr) {
		return nullptr;
	}
	iterator = IOService::getMatchingServices(matching);
	matching->release();
	if (iterator == nullptr) {
		return nullptr;
	}
	while (OSObject *object = iterator->getNextObject()) {
		IOService *service = OSDynamicCast(IOService, object);
		IOMedia *media = (service != nullptr) ?
		    static_cast<IOMedia *>(service) : nullptr;
		OSBoolean *whole;
		OSNumber *baseProperty;
		OSNumber *sizeProperty;

		if ((media == nullptr) || !ancestryContains(media)) {
			continue;
		}
		whole = OSDynamicCast(OSBoolean,
		    media->getProperty(kIOMediaWholeKey));
		if ((whole == nullptr) || whole->getValue()) {
			continue;
		}
		baseProperty = OSDynamicCast(OSNumber,
		    media->getProperty(kIOMediaBaseKey));
		sizeProperty = OSDynamicCast(OSNumber,
		    media->getProperty(kIOMediaSizeKey));
		if ((baseProperty == nullptr) || (sizeProperty == nullptr)) {
			continue;
		}
		if (baseProperty->unsigned64BitValue() != base) {
			continue;
		}
		if (sizeProperty->unsigned64BitValue() != size) {
			continue;
		}
		(*count)++;
		if (found == nullptr) {
			found = media;
			found->retain();
		}
	}
	iterator->release();
	return found;
}

IOService *
Gta4lEmmcBlock::findGuidScheme(IOMedia *whole)
{
	OSIterator *iterator;
	IOService *found = nullptr;
	uint32_t count = 0;

	if (whole == nullptr) {
		return nullptr;
	}
	/*
	 * The partition scheme is attached to the whole media as a direct
	 * service-plane child before it is probed. The pinned scheme does not
	 * register itself, so a matched-state walk cannot see it. Enumerate
	 * the selected media's own children instead; the matched-state walk
	 * would only find schemes that registered, which is not required.
	 */
	iterator = whole->getChildIterator(gIOServicePlane);
	if (iterator == nullptr) {
		return nullptr;
	}
	while (OSObject *object = iterator->getNextObject()) {
		IOService *scheme;
		OSString *uuid;

		/*
		 * The pinned scheme class lives in the prelinked storage
		 * kext and its metaClass is not exported to the kernel
		 * link, so OSDynamicCast cannot reference it. Match the
		 * registered class by name; the provider, UUID and
		 * exactly-one guards still constrain the result.
		 */
		if (object->metaCast("IOGUIDPartitionScheme") == nullptr) {
			continue;
		}
		scheme = static_cast<IOService *>(object);
		if (scheme->getProvider() != whole) {
			continue;
		}
		uuid = OSDynamicCast(OSString,
		    scheme->getProperty(kIOGUIDPartitionSchemeUUIDKey));
		if (uuid == nullptr) {
			continue;
		}
		count++;
		if (found == nullptr) {
			found = scheme;
			found->retain();
		}
	}
	iterator->release();
	if (count != 1u) {
		if (found != nullptr) {
			found->release();
		}
		return nullptr;
	}
	return found;
}

uint32_t
Gta4lEmmcBlock::snapshotPartitionMedia(IOService *scheme, IOMedia *whole,
    uint32_t *propErrors, uint32_t *nested)
{
	OSDictionary *matching;
	OSIterator *iterator;
	uint32_t count = 0;
	uint64_t wholeSize =
	    (uint64_t)capacityBlocks * GTA4L_EMMC_BLOCK_BYTES;
	struct gta4l_emmc_block_partmap_media
	    (&partmapMedia)[GTA4L_EMMC_BLOCK_PARTMAP_MAX_MEDIA] =
	    partmapScratch->media;

	if ((propErrors == nullptr) || (nested == nullptr)) {
		return 0;
	}
	*propErrors = 0;
	*nested = 0;
	matching = IOService::serviceMatching("IOMedia");
	if (matching == nullptr) {
		*propErrors = 1;
		return 0;
	}
	iterator = IOService::getMatchingServices(matching);
	matching->release();
	if (iterator == nullptr) {
		*propErrors = 1;
		return 0;
	}
	while (OSObject *object = iterator->getNextObject()) {
		IOService *service = OSDynamicCast(IOService, object);
		IOMedia *media = (service != nullptr) ?
		    static_cast<IOMedia *>(service) : nullptr;
		OSBoolean *wholeProperty;
		OSNumber *baseProperty;
		OSNumber *sizeProperty;
		OSString *contentProperty;
		uint64_t baseValue;
		uint64_t sizeValue;

		if ((media == nullptr) || !ancestryContains(media)) {
			continue;
		}
		if (media == whole) {
			continue;
		}
		if (media->getProvider() != scheme) {
			(*nested)++;
			continue;
		}
		wholeProperty = OSDynamicCast(OSBoolean,
		    media->getProperty(kIOMediaWholeKey));
		baseProperty = OSDynamicCast(OSNumber,
		    media->getProperty(kIOMediaBaseKey));
		sizeProperty = OSDynamicCast(OSNumber,
		    media->getProperty(kIOMediaSizeKey));
		contentProperty = OSDynamicCast(OSString,
		    media->getProperty(kIOMediaContentKey));
		if ((wholeProperty == nullptr) || wholeProperty->getValue() ||
		    (baseProperty == nullptr) || (sizeProperty == nullptr) ||
		    (contentProperty == nullptr)) {
			if (*propErrors < 255u) {
				(*propErrors)++;
			}
			continue;
		}
		baseValue = baseProperty->unsigned64BitValue();
		sizeValue = sizeProperty->unsigned64BitValue();
		if (gta4l_emmc_block_partmap_media_check(baseValue, sizeValue,
		    wholeSize) != 0) {
			if (*propErrors < 255u) {
				(*propErrors)++;
			}
			continue;
		}
		if (count >= GTA4L_EMMC_BLOCK_PARTMAP_MAX_MEDIA) {
			if (*propErrors < 255u) {
				(*propErrors)++;
			}
			continue;
		}
		partmapMedia[count].base = baseValue;
		partmapMedia[count].size = sizeValue;
		count++;
	}
	iterator->release();
	return count;
}

uint64_t
Gta4lEmmcBlock::partreadElapsedMs()
{
	uint64_t now = gta4l_emmc_platform_counter();
	uint64_t hz = gta4l_emmc_platform_counter_hz();
	uint64_t ticks_per_ms;

	if (hz == 0) {
		return 0;
	}
	ticks_per_ms = hz / 1000u;
	if (ticks_per_ms == 0) {
		ticks_per_ms = 1;
	}
	return (now - partreadReadStart) / ticks_per_ms;
}

void
Gta4lEmmcBlock::releasePartreadMedia()
{
	if (partreadBootOpen && (partreadBoot != nullptr)) {
		partreadBoot->close(this, 0);
		partreadBootOpen = false;
	}
	if (partreadBoot != nullptr) {
		partreadBoot->release();
		partreadBoot = nullptr;
	}
	if (partreadWholeOpen && (partreadWhole != nullptr)) {
		partreadWhole->close(this, 0);
		partreadWholeOpen = false;
	}
	if (partreadWhole != nullptr) {
		partreadWhole->release();
		partreadWhole = nullptr;
	}
}

void
Gta4lEmmcBlock::partreadReportFailure(uint32_t reason)
{
	IOLockLock(reportLock);
	report.partread_reason = reason;
	report.partread_complete = 0;
	if (reason == GTA4L_EMMC_BLOCK_PARTREAD_REASON_MEDIA) {
		report.partread_media = 1;
	}
	if (reason == GTA4L_EMMC_BLOCK_PARTREAD_REASON_PART) {
		report.partread_part = 1;
	}
	if (reason == GTA4L_EMMC_BLOCK_PARTREAD_REASON_BUDGET) {
		report.partread_budget = 1;
	}
	IOLockUnlock(reportLock);
	releasePartreadMedia();
	panicWithReport();
}

void
Gta4lEmmcBlock::partreadReportCancel()
{
	IOLockLock(reportLock);
	report.partread_cancel = 1;
	report.partread_complete = 0;
	IOLockUnlock(reportLock);
	releasePartreadMedia();
	reportDone = true;
}

uint64_t
Gta4lEmmcBlock::deblockElapsedMs()
{
	uint64_t now = gta4l_emmc_platform_counter();
	uint64_t hz = gta4l_emmc_platform_counter_hz();
	uint64_t ticks_per_ms;

	if (hz == 0) {
		return 0;
	}
	ticks_per_ms = hz / 1000u;
	if (ticks_per_ms == 0) {
		ticks_per_ms = 1;
	}
	return (now - deblockReadStart) / ticks_per_ms;
}

void
Gta4lEmmcBlock::releaseDeblockMedia()
{
	if (deblockBootOpen && (deblockBoot != nullptr)) {
		deblockBoot->close(this, 0);
		deblockBootOpen = false;
	}
	if (deblockBoot != nullptr) {
		deblockBoot->release();
		deblockBoot = nullptr;
	}
	if (deblockWholeOpen && (deblockWhole != nullptr)) {
		deblockWhole->close(this, 0);
		deblockWholeOpen = false;
	}
	if (deblockWhole != nullptr) {
		deblockWhole->release();
		deblockWhole = nullptr;
	}
}

void
Gta4lEmmcBlock::deblockReportFailure(uint32_t reason)
{
	IOLockLock(reportLock);
	report.deblock_reason = reason;
	report.deblock_complete = 0;
	if (reason == GTA4L_EMMC_BLOCK_DEBLOCK_REASON_MEDIA) {
		report.deblock_media = 1;
	}
	if (reason == GTA4L_EMMC_BLOCK_DEBLOCK_REASON_PART) {
		report.deblock_part = 1;
	}
	if (reason == GTA4L_EMMC_BLOCK_DEBLOCK_REASON_BUDGET) {
		report.deblock_budget = 1;
	}
	IOLockUnlock(reportLock);
	releaseDeblockMedia();
	panicWithReport();
}

void
Gta4lEmmcBlock::deblockReportCancel()
{
	IOLockLock(reportLock);
	report.deblock_cancel = 1;
	report.deblock_reason = GTA4L_EMMC_BLOCK_DEBLOCK_REASON_CANCEL;
	report.deblock_complete = 0;
	IOLockUnlock(reportLock);
	releaseDeblockMedia();
	reportDone = true;
}

uint64_t
Gta4lEmmcBlock::breakupElapsedMs()
{
	uint64_t now = gta4l_emmc_platform_counter();
	uint64_t hz = gta4l_emmc_platform_counter_hz();
	uint64_t ticks_per_ms;

	if (hz == 0) {
		return 0;
	}
	ticks_per_ms = hz / 1000u;
	if (ticks_per_ms == 0) {
		ticks_per_ms = 1;
	}
	return (now - breakupReadStart) / ticks_per_ms;
}

void
Gta4lEmmcBlock::releaseBreakupMedia()
{
	if (breakupBootOpen && (breakupBoot != nullptr)) {
		breakupBoot->close(this, 0);
		breakupBootOpen = false;
	}
	if (breakupBoot != nullptr) {
		breakupBoot->release();
		breakupBoot = nullptr;
	}
	if (breakupWholeOpen && (breakupWhole != nullptr)) {
		breakupWhole->close(this, 0);
		breakupWholeOpen = false;
	}
	if (breakupWhole != nullptr) {
		breakupWhole->release();
		breakupWhole = nullptr;
	}
}

void
Gta4lEmmcBlock::breakupReportFailure(uint32_t reason)
{
	IOLockLock(reportLock);
	report.breakup_reason = reason;
	report.breakup_complete = 0;
	breakupActive = false;
	if (reason == GTA4L_EMMC_BLOCK_BREAKUP_REASON_MEDIA) {
		report.breakup_media = 1;
	}
	if (reason == GTA4L_EMMC_BLOCK_BREAKUP_REASON_PART) {
		report.breakup_part = 1;
	}
	if (reason == GTA4L_EMMC_BLOCK_BREAKUP_REASON_BUDGET) {
		report.breakup_budget = 1;
	}
	IOLockUnlock(reportLock);
	releaseBreakupMedia();
	panicWithReport();
}

void
Gta4lEmmcBlock::breakupReportCancel()
{
	IOLockLock(reportLock);
	report.breakup_cancel = 1;
	report.breakup_reason = GTA4L_EMMC_BLOCK_BREAKUP_REASON_CANCEL;
	report.breakup_complete = 0;
	breakupActive = false;
	IOLockUnlock(reportLock);
	releaseBreakupMedia();
	reportDone = true;
}

void
Gta4lEmmcBlock::breakupObserve(IOMemoryDescriptor *buffer, UInt64 block,
    UInt64 nblks)
{
	uint32_t tag;
	uint32_t order = 0;
	uint64_t end;

	if (!breakupMode || (buffer == nullptr)) {
		return;
	}
	tag = (uint32_t)buffer->getTag();
	IOLockLock(reportLock);
	if (!breakupActive) {
		IOLockUnlock(reportLock);
		return;
	}
	if ((tag == 0) &&
	    ((block < breakupActiveFirst) || (block >= breakupActiveEnd))) {
		if (breakupObservedForeign != 0xffffffffu) {
			breakupObservedForeign++;
		}
		IOLockUnlock(reportLock);
		return;
	}
	if ((tag != 0) && (tag != breakupActiveTag)) {
		if (breakupObservedForeign != 0xffffffffu) {
			breakupObservedForeign++;
		}
		IOLockUnlock(reportLock);
		return;
	}
	if (nblks > GTA4L_EMMC_BLOCK_BREAKUP_READ_BLOCKS) {
		order = 1;
	}
	if ((breakupActiveMax != 0) && (nblks > breakupActiveMax)) {
		order = 1;
	}
	if ((breakupActiveSubrequests != 0) &&
	    (breakupObservedSubrequests >= breakupActiveSubrequests)) {
		order = 1;
	}
	if (block != breakupActiveNext) {
		order = 1;
	}
	end = (nblks > (~0ull - block)) ? ~0ull : (block + nblks);
	if (end > breakupActiveEnd) {
		order = 1;
	}
	if (breakupObservedSubrequests != 0xffffffffu) {
		breakupObservedSubrequests++;
	}
	if (nblks > 0xffffffffull) {
		breakupObservedBlocks = 0xffffffffu;
	} else if (breakupObservedBlocks <=
	    (0xffffffffu - (uint32_t)nblks)) {
		breakupObservedBlocks += (uint32_t)nblks;
	} else {
		breakupObservedBlocks = 0xffffffffu;
	}
	if (nblks > 0xffffffffull) {
		breakupObservedMax = 0xffffffffu;
	} else if ((uint32_t)nblks > breakupObservedMax) {
		breakupObservedMax = (uint32_t)nblks;
	}
	if (order != 0) {
		breakupObservedOrder = 1;
	} else {
		breakupActiveNext = end;
	}
	IOLockUnlock(reportLock);
}

uint64_t
Gta4lEmmcBlock::sweepElapsedMs()
{
	uint64_t now = gta4l_emmc_platform_counter();
	uint64_t hz = gta4l_emmc_platform_counter_hz();
	uint64_t ticks_per_ms;

	if (hz == 0) {
		return 0;
	}
	ticks_per_ms = hz / 1000u;
	if (ticks_per_ms == 0) {
		ticks_per_ms = 1;
	}
	return (now - sweepReadStart) / ticks_per_ms;
}

void
Gta4lEmmcBlock::releaseSweepMedia()
{
	if (sweepBootOpen && (sweepBoot != nullptr)) {
		sweepBoot->close(this, 0);
		sweepBootOpen = false;
	}
	if (sweepBoot != nullptr) {
		sweepBoot->release();
		sweepBoot = nullptr;
	}
	if (sweepWholeOpen && (sweepWhole != nullptr)) {
		sweepWhole->close(this, 0);
		sweepWholeOpen = false;
	}
	if (sweepWhole != nullptr) {
		sweepWhole->release();
		sweepWhole = nullptr;
	}
}

void
Gta4lEmmcBlock::sweepReportFailure(uint32_t reason)
{
	IOLockLock(reportLock);
	report.sweep_reason = reason;
	report.sweep_complete = 0;
	sweepActive = false;
	if (reason == GTA4L_EMMC_BLOCK_SWEEP_REASON_MEDIA) {
		report.sweep_media = 1;
	}
	if (reason == GTA4L_EMMC_BLOCK_SWEEP_REASON_PART) {
		report.sweep_part = 1;
	}
	if (reason == GTA4L_EMMC_BLOCK_SWEEP_REASON_BUDGET) {
		report.sweep_budget = 1;
	}
	IOLockUnlock(reportLock);
	releaseSweepMedia();
	panicWithReport();
}

void
Gta4lEmmcBlock::sweepReportCancel()
{
	IOLockLock(reportLock);
	report.sweep_cancel = 1;
	report.sweep_reason = GTA4L_EMMC_BLOCK_SWEEP_REASON_CANCEL;
	report.sweep_complete = 0;
	sweepActive = false;
	IOLockUnlock(reportLock);
	releaseSweepMedia();
	reportDone = true;
}

void
Gta4lEmmcBlock::sweepObserve(IOMemoryDescriptor *buffer, UInt64 block,
    UInt64 nblks)
{
	uint32_t tag;
	uint32_t order = 0;
	uint64_t end;

	if (!sweepMode || (buffer == nullptr)) {
		return;
	}
	tag = (uint32_t)buffer->getTag();
	IOLockLock(reportLock);
	if (!sweepActive) {
		IOLockUnlock(reportLock);
		return;
	}
	if ((tag == 0) &&
	    ((block < sweepActiveFirst) || (block >= sweepActiveEnd))) {
		if (sweepObservedForeign != 0xffffffffu) {
			sweepObservedForeign++;
		}
		IOLockUnlock(reportLock);
		return;
	}
	if ((tag != 0) && (tag != sweepActiveTag)) {
		if (sweepObservedForeign != 0xffffffffu) {
			sweepObservedForeign++;
		}
		IOLockUnlock(reportLock);
		return;
	}
	if (nblks > GTA4L_EMMC_BLOCK_SWEEP_READ_BLOCKS) {
		order = 1;
	}
	if ((sweepActiveMax != 0) && (nblks > sweepActiveMax)) {
		order = 1;
	}
	if ((sweepActiveSubrequests != 0) &&
	    (sweepObservedSubrequests >= sweepActiveSubrequests)) {
		order = 1;
	}
	if (block != sweepActiveNext) {
		order = 1;
	}
	end = (nblks > (~0ull - block)) ? ~0ull : (block + nblks);
	if (end > sweepActiveEnd) {
		order = 1;
	}
	if (sweepObservedSubrequests != 0xffffffffu) {
		sweepObservedSubrequests++;
	}
	if (nblks > 0xffffffffull) {
		sweepObservedBlocks = 0xffffffffu;
	} else if (sweepObservedBlocks <=
	    (0xffffffffu - (uint32_t)nblks)) {
		sweepObservedBlocks += (uint32_t)nblks;
	} else {
		sweepObservedBlocks = 0xffffffffu;
	}
	if (nblks > 0xffffffffull) {
		sweepObservedMax = 0xffffffffu;
	} else if ((uint32_t)nblks > sweepObservedMax) {
		sweepObservedMax = (uint32_t)nblks;
	}
	if (order != 0) {
		sweepObservedOrder = 1;
	} else {
		sweepActiveNext = end;
	}
	IOLockUnlock(reportLock);
}

int
Gta4lEmmcBlock::readSweepReference(uint64_t firstBlock, uint32_t blocks,
    uint32_t *readBytes, int32_t *failStatus)
{
	uint32_t index;
	int result;

	if ((readBytes == nullptr) || (failStatus == nullptr) ||
	    (gate == nullptr)) {
		return -1;
	}
	*readBytes = 0;
	*failStatus = 0;
	IOLockLock(gate);
	for (index = 0; index < blocks; index++) {
#ifdef GTA4L_EMMC_BLOCK_HOST_TEST
		if ((gta4l_test.sweep_reference_short_at >= 0) &&
		    ((uint32_t)gta4l_test.sweep_reference_short_at ==
		    gta4l_test.read_calls)) {
			*readBytes += (index *
			    GTA4L_EMMC_BLOCK_BYTES) + 1u;
			IOLockUnlock(gate);
			return 0;
		}
#endif
		result = gta4l_emmc_read_block(&host, firstBlock + index,
		    sweepReference +
		    ((uint64_t)index * GTA4L_EMMC_BLOCK_BYTES));
		if (result != 0) {
			*failStatus = (int32_t)result;
			IOLockUnlock(gate);
			return -1;
		}
		*readBytes += GTA4L_EMMC_BLOCK_BYTES;
	}
	IOLockUnlock(gate);
	return 0;
}

void
Gta4lEmmcBlock::runPartitionRead()
{
	uint32_t wholeCount = 0;
	uint32_t partCount = 0;
	uint32_t waited = 0;
	uint32_t index;
	uint32_t cases;
	uint32_t passed = 0;
	uint32_t failed = 0;
	uint32_t reads = 0;
	uint32_t blocks = 0;
	uint32_t bytes = 0;
	uint32_t fails = 0;
	uint32_t reason = GTA4L_EMMC_BLOCK_PARTREAD_REASON_NONE;
	uint32_t complete;
	uint32_t budget = 0;
	uint32_t writable;
	uint64_t wholeSize;
	OSBoolean *writableProperty;
	OSString *contentProperty;
	int check;
	uint8_t digest[32];

	bzero(digest, sizeof(digest));
	partreadWhole = nullptr;
	partreadBoot = nullptr;
	partreadWholeOpen = false;
	partreadBootOpen = false;
	IOLockLock(reportLock);
	report.partread_cases = gta4l_emmc_block_partread_case_count();
	report.partread_reason = GTA4L_EMMC_BLOCK_PARTREAD_REASON_MEDIA;
	report.partread_capacity = capacityBlocks;
	IOLockUnlock(reportLock);

	while (waited < GTA4L_EMMC_BLOCK_MEDIA_WAIT_MS) {
		if (reportCancel) {
			partreadReportCancel();
			return;
		}
		wholeCount = 0;
		partreadWhole = findExactWholeMedia(&wholeCount);
		if (wholeCount > 1u) {
			partreadReportFailure(
			    GTA4L_EMMC_BLOCK_PARTREAD_REASON_MEDIA);
			return;
		}
		if ((partreadWhole != nullptr) && (wholeCount == 1u)) {
			break;
		}
		if (partreadWhole != nullptr) {
			partreadWhole->release();
			partreadWhole = nullptr;
		}
		IOSleep(GTA4L_EMMC_BLOCK_MEDIA_STEP_MS);
		waited += GTA4L_EMMC_BLOCK_MEDIA_STEP_MS;
	}
	if (partreadWhole == nullptr) {
		partreadReportFailure(GTA4L_EMMC_BLOCK_PARTREAD_REASON_MEDIA);
		return;
	}

	wholeSize = (uint64_t)capacityBlocks * GTA4L_EMMC_BLOCK_BYTES;
	writableProperty = OSDynamicCast(OSBoolean,
	    partreadWhole->getProperty(kIOMediaWritableKey));
	contentProperty = OSDynamicCast(OSString,
	    partreadWhole->getProperty(kIOMediaContentKey));
	writable = ((writableProperty != nullptr) &&
	    writableProperty->getValue()) ? 1u : 0u;
	copyContent(mediaContent, (contentProperty != nullptr) ?
	    contentProperty->getCStringNoCopy() : nullptr);
	IOLockLock(reportLock);
	report.media_valid = 1;
	report.whole = 1;
	report.base = 0;
	report.size = wholeSize;
	report.writable = writable;
	report.content = mediaContent;
	report.partread_capacity = capacityBlocks;
	IOLockUnlock(reportLock);
	check = gta4l_emmc_block_media_check(0, wholeSize, capacityBlocks, 1,
	    (int)writable);
	if (check != 0) {
		partreadReportFailure(GTA4L_EMMC_BLOCK_PARTREAD_REASON_MEDIA);
		return;
	}
	if (!partreadWhole->open(this, 0, kIOStorageAccessReader)) {
		partreadReportFailure(GTA4L_EMMC_BLOCK_PARTREAD_REASON_OPEN);
		return;
	}
	partreadWholeOpen = true;
	partreadReadStart = gta4l_emmc_platform_counter();

	cases = gta4l_emmc_block_partread_case_count();
	for (index = 0; index < cases; index++) {
		const struct gta4l_emmc_block_partread_case *item =
		    gta4l_emmc_block_partread_case_at(index);
		IOMedia *media = nullptr;
		IOMemoryDescriptor *descriptor;
		UInt64 actual = 0;
		uint64_t offsetBytes = 0;
		uint32_t blockCount = 0;
		uint32_t expectedBytes;
		uint32_t caseReason = GTA4L_EMMC_BLOCK_PARTREAD_REASON_NONE;
		uint32_t ok = 0;
		int32_t caseStatus = 0;
		uint64_t caseActual = 0;
		IOReturn status;

		bzero(digest, sizeof(digest));
		if (reportCancel) {
			partreadReportCancel();
			return;
		}
		if (partreadElapsedMs() >=
		    GTA4L_EMMC_BLOCK_PARTREAD_READ_BUDGET_MS) {
			budget = 1;
			break;
		}
		if (item == nullptr) {
			caseReason = GTA4L_EMMC_BLOCK_PARTREAD_REASON_ARG;
		} else {
			blockCount = item->blocks;
			if ((blockCount == 0) || (blockCount >
			    GTA4L_EMMC_BLOCK_PARTREAD_MAX_BLOCKS)) {
				caseReason = GTA4L_EMMC_BLOCK_PARTREAD_REASON_ARG;
			}
		}
		if ((item != nullptr) &&
		    (caseReason == GTA4L_EMMC_BLOCK_PARTREAD_REASON_NONE)) {
			if (item->target ==
			    GTA4L_EMMC_BLOCK_PARTREAD_TARGET_WHOLE) {
				media = partreadWhole;
				if (item->from_end_blocks != 0u) {
					if ((uint64_t)item->from_end_blocks >
					    (uint64_t)capacityBlocks) {
						caseReason =
						    GTA4L_EMMC_BLOCK_PARTREAD_REASON_ARG;
					} else {
						offsetBytes =
						    ((uint64_t)capacityBlocks -
						    item->from_end_blocks) *
						    GTA4L_EMMC_BLOCK_BYTES;
					}
				} else {
					offsetBytes = item->offset;
				}
				if ((caseReason ==
				    GTA4L_EMMC_BLOCK_PARTREAD_REASON_NONE) &&
				    (((offsetBytes %
				    GTA4L_EMMC_BLOCK_BYTES) != 0u) ||
				    (offsetBytes > wholeSize) ||
				    ((uint64_t)blockCount *
				    GTA4L_EMMC_BLOCK_BYTES >
				    wholeSize - offsetBytes))) {
					caseReason =
					    GTA4L_EMMC_BLOCK_PARTREAD_REASON_ARG;
				}
			} else if (item->target ==
			    GTA4L_EMMC_BLOCK_PARTREAD_TARGET_BOOT) {
				if (partreadBoot == nullptr) {
					uint32_t waitPart = 0;

					while (waitPart <
					    GTA4L_EMMC_BLOCK_PARTREAD_DEADLINE_MS) {
						if (reportCancel) {
							partreadReportCancel();
							return;
						}
						partCount = 0;
						partreadBoot = findPartitionMedia(
						    GTA4L_EMMC_BLOCK_PARTREAD_BOOT_BASE_BYTES,
						    GTA4L_EMMC_BLOCK_PARTREAD_BOOT_SIZE_BYTES,
						    &partCount);
						if (partCount > 1u) {
							partreadReportFailure(
							    GTA4L_EMMC_BLOCK_PARTREAD_REASON_PART);
							return;
						}
						if ((partreadBoot != nullptr) &&
						    (partCount == 1u)) {
							break;
						}
						if (partreadBoot != nullptr) {
							partreadBoot->release();
							partreadBoot = nullptr;
						}
						IOSleep(GTA4L_EMMC_BLOCK_PARTREAD_STEP_MS);
						waitPart +=
						    GTA4L_EMMC_BLOCK_PARTREAD_STEP_MS;
					}
					if (partreadBoot == nullptr) {
						partreadReportFailure(
						    GTA4L_EMMC_BLOCK_PARTREAD_REASON_PART);
						return;
					}
					if (!partreadBoot->open(this, 0,
					    kIOStorageAccessReader)) {
						partreadReportFailure(
						    GTA4L_EMMC_BLOCK_PARTREAD_REASON_OPEN);
						return;
					}
					partreadBootOpen = true;
				}
				media = partreadBoot;
				offsetBytes = item->offset;
				if (((offsetBytes %
				    GTA4L_EMMC_BLOCK_BYTES) != 0u) ||
				    (offsetBytes >
				    GTA4L_EMMC_BLOCK_PARTREAD_BOOT_SIZE_BYTES) ||
				    ((uint64_t)blockCount *
				    GTA4L_EMMC_BLOCK_BYTES >
				    GTA4L_EMMC_BLOCK_PARTREAD_BOOT_SIZE_BYTES -
				    offsetBytes)) {
					caseReason =
					    GTA4L_EMMC_BLOCK_PARTREAD_REASON_ARG;
				}
			} else {
				caseReason = GTA4L_EMMC_BLOCK_PARTREAD_REASON_ARG;
			}
		}

		if (caseReason == GTA4L_EMMC_BLOCK_PARTREAD_REASON_NONE) {
			expectedBytes = blockCount * GTA4L_EMMC_BLOCK_BYTES;
			descriptor = IOMemoryDescriptor::withAddress(
			    partreadBuffer, expectedBytes, kIODirectionIn);
			if (descriptor == nullptr) {
				caseReason =
				    GTA4L_EMMC_BLOCK_PARTREAD_REASON_DESC;
			} else {
				status = media->read(this, offsetBytes,
				    descriptor, nullptr, &actual);
				descriptor->release();
				reads++;
				blocks += blockCount;
				bytes += (actual > 0xffffffffu) ?
				    0xffffffffu : (uint32_t)actual;
				caseStatus = (int32_t)status;
				caseActual = actual;
				if (status != kIOReturnSuccess) {
					caseReason =
					    GTA4L_EMMC_BLOCK_PARTREAD_REASON_READ;
					fails++;
				} else if (actual != expectedBytes) {
					caseReason =
					    GTA4L_EMMC_BLOCK_PARTREAD_REASON_SHORT;
					fails++;
				} else {
					gta4l_emmc_block_sha256(
					    partreadBuffer, expectedBytes,
					    digest);
					if (memcmp(digest, item->expected,
					    sizeof(digest)) != 0) {
						caseReason =
						    GTA4L_EMMC_BLOCK_PARTREAD_REASON_HASH;
					} else {
						ok = 1;
					}
				}
			}
		}

		if (caseReason == GTA4L_EMMC_BLOCK_PARTREAD_REASON_NONE) {
			passed++;
		} else {
			failed++;
			if (reason == GTA4L_EMMC_BLOCK_PARTREAD_REASON_NONE) {
				reason = caseReason;
				IOLockLock(reportLock);
				report.partread_fail_index = index;
				report.partread_fail_reason = caseReason;
				report.partread_fail_status = caseStatus;
				report.partread_fail_actual = caseActual;
				memcpy(report.partread_fail_digest, digest,
				    sizeof(report.partread_fail_digest));
				IOLockUnlock(reportLock);
			}
		}
		IOLockLock(reportLock);
		report.partread_passed = passed;
		report.partread_failed = failed;
		report.partread_reads = reads;
		report.partread_blocks = blocks;
		report.partread_bytes = bytes;
		report.partread_fails = fails;
		report.partread_last_index = index;
		report.partread_last_target =
		    (item != nullptr) ? item->target : 0u;
		report.partread_last_blocks = blockCount;
		report.partread_last_offset = offsetBytes;
		report.partread_last_ok = ok;
		report.partread_last_status = caseStatus;
		report.partread_last_actual = caseActual;
		if (ok != 0) {
			memcpy(report.partread_last_digest, digest,
			    sizeof(report.partread_last_digest));
		} else {
			bzero(report.partread_last_digest,
			    sizeof(report.partread_last_digest));
		}
		IOLockUnlock(reportLock);
	}

	complete = ((budget == 0) &&
	    (reason == GTA4L_EMMC_BLOCK_PARTREAD_REASON_NONE) &&
	    (failed == 0) && (passed == cases) && (cases != 0u)) ? 1u : 0u;
	IOLockLock(reportLock);
	report.partread_cases = cases;
	report.partread_passed = passed;
	report.partread_failed = failed;
	report.partread_reason = (reason !=
	    GTA4L_EMMC_BLOCK_PARTREAD_REASON_NONE) ? reason :
	    ((budget != 0) ? GTA4L_EMMC_BLOCK_PARTREAD_REASON_BUDGET :
	    GTA4L_EMMC_BLOCK_PARTREAD_REASON_NONE);
	report.partread_complete = complete;
	report.partread_reads = reads;
	report.partread_blocks = blocks;
	report.partread_bytes = bytes;
	report.partread_fails = fails;
	if (budget != 0) {
		report.partread_budget = 1;
	}
	IOLockUnlock(reportLock);
	releasePartreadMedia();
	panicWithReport();
}

void
Gta4lEmmcBlock::runDeblock()
{
	uint32_t wholeCount = 0;
	uint32_t partCount = 0;
	uint32_t waited = 0;
	uint32_t index;
	uint32_t cases;
	uint32_t passed = 0;
	uint32_t failed = 0;
	uint32_t reads = 0;
	uint32_t blocks = 0;
	uint32_t bytes = 0;
	uint32_t span = 0;
	uint32_t fails = 0;
	uint32_t reason = GTA4L_EMMC_BLOCK_DEBLOCK_REASON_NONE;
	uint32_t complete;
	uint32_t budget = 0;
	uint32_t writable;
	uint64_t wholeSize;
	OSBoolean *writableProperty;
	OSString *contentProperty;
	int check;
	uint8_t digest[32];

	bzero(digest, sizeof(digest));
	deblockWhole = nullptr;
	deblockBoot = nullptr;
	deblockWholeOpen = false;
	deblockBootOpen = false;
	IOLockLock(reportLock);
	report.deblock_cases = gta4l_emmc_block_deblock_case_count();
	report.deblock_reason = GTA4L_EMMC_BLOCK_DEBLOCK_REASON_MEDIA;
	report.deblock_capacity = capacityBlocks;
	report.deblock_segments = GTA4L_EMMC_BLOCK_DEBLOCK_SEGMENTS;
	IOLockUnlock(reportLock);

	while (waited < GTA4L_EMMC_BLOCK_MEDIA_WAIT_MS) {
		if (reportCancel) {
			deblockReportCancel();
			return;
		}
		wholeCount = 0;
		deblockWhole = findExactWholeMedia(&wholeCount);
		if (wholeCount > 1u) {
			deblockReportFailure(
			    GTA4L_EMMC_BLOCK_DEBLOCK_REASON_MEDIA);
			return;
		}
		if ((deblockWhole != nullptr) && (wholeCount == 1u)) {
			break;
		}
		if (deblockWhole != nullptr) {
			deblockWhole->release();
			deblockWhole = nullptr;
		}
		IOSleep(GTA4L_EMMC_BLOCK_MEDIA_STEP_MS);
		waited += GTA4L_EMMC_BLOCK_MEDIA_STEP_MS;
	}
	if (deblockWhole == nullptr) {
		deblockReportFailure(GTA4L_EMMC_BLOCK_DEBLOCK_REASON_MEDIA);
		return;
	}

	wholeSize = (uint64_t)capacityBlocks * GTA4L_EMMC_BLOCK_BYTES;
	writableProperty = OSDynamicCast(OSBoolean,
	    deblockWhole->getProperty(kIOMediaWritableKey));
	contentProperty = OSDynamicCast(OSString,
	    deblockWhole->getProperty(kIOMediaContentKey));
	writable = ((writableProperty != nullptr) &&
	    writableProperty->getValue()) ? 1u : 0u;
	copyContent(mediaContent, (contentProperty != nullptr) ?
	    contentProperty->getCStringNoCopy() : nullptr);
	IOLockLock(reportLock);
	report.media_valid = 1;
	report.whole = 1;
	report.base = 0;
	report.size = wholeSize;
	report.writable = writable;
	report.content = mediaContent;
	report.deblock_capacity = capacityBlocks;
	IOLockUnlock(reportLock);
	check = gta4l_emmc_block_media_check(0, wholeSize, capacityBlocks, 1,
	    (int)writable);
	if (check != 0) {
		deblockReportFailure(GTA4L_EMMC_BLOCK_DEBLOCK_REASON_MEDIA);
		return;
	}
	if (!deblockWhole->open(this, 0, kIOStorageAccessReader)) {
		deblockReportFailure(GTA4L_EMMC_BLOCK_DEBLOCK_REASON_OPEN);
		return;
	}
	deblockWholeOpen = true;
	deblockReadStart = gta4l_emmc_platform_counter();

	cases = gta4l_emmc_block_deblock_case_count();
	for (index = 0; index < cases; index++) {
		const struct gta4l_emmc_block_deblock_case *item =
		    gta4l_emmc_block_deblock_case_at(index);
		IOMedia *media = nullptr;
		IOMemoryDescriptor *descriptor;
		UInt64 actual = 0;
		uint64_t start = 0;
		uint64_t end;
		uint64_t alignedSpan = 0;
		uint64_t limit = 0;
		uint32_t length = 0;
		uint32_t caseSpan = 0;
		uint32_t caseReason = GTA4L_EMMC_BLOCK_DEBLOCK_REASON_NONE;
		uint32_t ok = 0;
		int32_t caseStatus = 0;
		uint64_t caseActual = 0;
		IOReturn status;

		bzero(digest, sizeof(digest));
		if (reportCancel) {
			deblockReportCancel();
			return;
		}
		if (deblockElapsedMs() >=
		    GTA4L_EMMC_BLOCK_DEBLOCK_READ_BUDGET_MS) {
			budget = 1;
			break;
		}
		if (item == nullptr) {
			caseReason = GTA4L_EMMC_BLOCK_DEBLOCK_REASON_ARG;
		} else {
			start = item->start;
			length = item->length;
			if ((length == 0u) ||
			    (length > GTA4L_EMMC_BLOCK_DEBLOCK_MAX_BYTES)) {
				caseReason =
				    GTA4L_EMMC_BLOCK_DEBLOCK_REASON_ARG;
			}
		}
		if ((item != nullptr) &&
		    (caseReason == GTA4L_EMMC_BLOCK_DEBLOCK_REASON_NONE)) {
			if (item->target ==
			    GTA4L_EMMC_BLOCK_DEBLOCK_TARGET_WHOLE) {
				media = deblockWhole;
				limit = wholeSize;
			} else if (item->target ==
			    GTA4L_EMMC_BLOCK_DEBLOCK_TARGET_BOOT) {
				if (deblockBoot == nullptr) {
					uint32_t waitPart = 0;

					while (waitPart <
					    GTA4L_EMMC_BLOCK_DEBLOCK_DEADLINE_MS) {
						if (reportCancel) {
							deblockReportCancel();
							return;
						}
						partCount = 0;
						deblockBoot = findPartitionMedia(
						    GTA4L_EMMC_BLOCK_PARTREAD_BOOT_BASE_BYTES,
						    GTA4L_EMMC_BLOCK_PARTREAD_BOOT_SIZE_BYTES,
						    &partCount);
						if (partCount > 1u) {
							deblockReportFailure(
							    GTA4L_EMMC_BLOCK_DEBLOCK_REASON_PART);
							return;
						}
						if ((deblockBoot != nullptr) &&
						    (partCount == 1u)) {
							break;
						}
						if (deblockBoot != nullptr) {
							deblockBoot->release();
							deblockBoot = nullptr;
						}
						IOSleep(GTA4L_EMMC_BLOCK_DEBLOCK_STEP_MS);
						waitPart +=
						    GTA4L_EMMC_BLOCK_DEBLOCK_STEP_MS;
					}
					if (deblockBoot == nullptr) {
						deblockReportFailure(
						    GTA4L_EMMC_BLOCK_DEBLOCK_REASON_PART);
						return;
					}
					if (!deblockBoot->open(this, 0,
					    kIOStorageAccessReader)) {
						deblockReportFailure(
						    GTA4L_EMMC_BLOCK_DEBLOCK_REASON_OPEN);
						return;
					}
					deblockBootOpen = true;
				}
				media = deblockBoot;
				limit =
				    GTA4L_EMMC_BLOCK_PARTREAD_BOOT_SIZE_BYTES;
			} else {
				caseReason =
				    GTA4L_EMMC_BLOCK_DEBLOCK_REASON_ARG;
			}
		}
		if (caseReason == GTA4L_EMMC_BLOCK_DEBLOCK_REASON_NONE) {
			if ((start > limit) ||
			    ((uint64_t)length > limit - start)) {
				caseReason =
				    GTA4L_EMMC_BLOCK_DEBLOCK_REASON_ARG;
			} else {
				end = start + length;
				alignedSpan =
				    (((end +
				    GTA4L_EMMC_BLOCK_DEBLOCK_SECTOR_BYTES - 1u) /
				    GTA4L_EMMC_BLOCK_DEBLOCK_SECTOR_BYTES) *
				    GTA4L_EMMC_BLOCK_DEBLOCK_SECTOR_BYTES) -
				    ((start /
				    GTA4L_EMMC_BLOCK_DEBLOCK_SECTOR_BYTES) *
				    GTA4L_EMMC_BLOCK_DEBLOCK_SECTOR_BYTES);
				if ((alignedSpan == 0u) ||
				    (alignedSpan >
				    GTA4L_EMMC_BLOCK_MAX_BYTES)) {
					caseReason =
					    GTA4L_EMMC_BLOCK_DEBLOCK_REASON_ARG;
				} else {
					caseSpan = (uint32_t)alignedSpan;
				}
			}
		}

		if (caseReason == GTA4L_EMMC_BLOCK_DEBLOCK_REASON_NONE) {
			descriptor = IOMemoryDescriptor::withAddress(
			    deblockBuffer, length, kIODirectionIn);
			if (descriptor == nullptr) {
				caseReason =
				    GTA4L_EMMC_BLOCK_DEBLOCK_REASON_DESC;
			} else {
				status = media->read(this, start,
				    descriptor, nullptr, &actual);
				descriptor->release();
				reads++;
				span += caseSpan;
				blocks += caseSpan /
				    GTA4L_EMMC_BLOCK_DEBLOCK_SECTOR_BYTES;
				bytes += length;
				caseStatus = (int32_t)status;
				caseActual = actual;
				if (status != kIOReturnSuccess) {
					caseReason =
					    GTA4L_EMMC_BLOCK_DEBLOCK_REASON_READ;
					fails++;
				} else if (actual != length) {
					caseReason =
					    GTA4L_EMMC_BLOCK_DEBLOCK_REASON_SHORT;
					fails++;
				} else {
					gta4l_emmc_block_sha256(
					    deblockBuffer, length, digest);
					if (memcmp(digest, item->expected,
					    sizeof(digest)) != 0) {
						caseReason =
						    GTA4L_EMMC_BLOCK_DEBLOCK_REASON_HASH;
					} else {
						ok = 1;
					}
				}
			}
		}

		if (caseReason == GTA4L_EMMC_BLOCK_DEBLOCK_REASON_NONE) {
			passed++;
		} else {
			failed++;
			if (reason == GTA4L_EMMC_BLOCK_DEBLOCK_REASON_NONE) {
				reason = caseReason;
				IOLockLock(reportLock);
				report.deblock_fail_index = index;
				report.deblock_fail_reason = caseReason;
				report.deblock_fail_status = caseStatus;
				report.deblock_fail_actual = caseActual;
				memcpy(report.deblock_fail_digest, digest,
				    sizeof(report.deblock_fail_digest));
				IOLockUnlock(reportLock);
			}
		}
		IOLockLock(reportLock);
		report.deblock_passed = passed;
		report.deblock_failed = failed;
		report.deblock_reads = reads;
		report.deblock_blocks = blocks;
		report.deblock_bytes = bytes;
		report.deblock_span = span;
		report.deblock_fails = fails;
		report.deblock_last_index = index;
		report.deblock_last_target =
		    (item != nullptr) ? item->target : 0u;
		report.deblock_last_start = start;
		report.deblock_last_length = length;
		report.deblock_last_span = caseSpan;
		report.deblock_last_status = caseStatus;
		report.deblock_last_actual = caseActual;
		if (ok != 0) {
			memcpy(report.deblock_last_digest, digest,
			    sizeof(report.deblock_last_digest));
		} else {
			bzero(report.deblock_last_digest,
			    sizeof(report.deblock_last_digest));
		}
		IOLockUnlock(reportLock);
	}

	if (reportCancel) {
		deblockReportCancel();
		return;
	}

	IOLockLock(reportLock);
	report.deblock_cases = cases;
	report.deblock_passed = passed;
	report.deblock_failed = failed;
	report.deblock_reason = (reason !=
	    GTA4L_EMMC_BLOCK_DEBLOCK_REASON_NONE) ? reason :
	    ((budget != 0) ? GTA4L_EMMC_BLOCK_DEBLOCK_REASON_BUDGET :
	    GTA4L_EMMC_BLOCK_DEBLOCK_REASON_NONE);
	report.deblock_reads = reads;
	report.deblock_blocks = blocks;
	report.deblock_bytes = bytes;
	report.deblock_span = span;
	report.deblock_fails = fails;
	if (budget != 0) {
		report.deblock_budget = 1;
	}
	complete = ((report.deblock_cases != 0u) &&
	    (report.deblock_passed == report.deblock_cases) &&
	    (report.deblock_failed == 0u) &&
	    (report.deblock_reason == GTA4L_EMMC_BLOCK_DEBLOCK_REASON_NONE) &&
	    (report.deblock_cancel == 0u) &&
	    (report.deblock_budget == 0u) &&
	    (report.deblock_media == 0u) &&
	    (report.deblock_part == 0u) &&
	    (report.deblock_segments ==
	    GTA4L_EMMC_BLOCK_DEBLOCK_SEGMENTS)) ? 1u : 0u;
	report.deblock_complete = complete;
	IOLockUnlock(reportLock);
	releaseDeblockMedia();
	panicWithReport();
}

void
Gta4lEmmcBlock::runBreakup()
{
	uint32_t wholeCount = 0;
	uint32_t partCount = 0;
	uint32_t waited = 0;
	uint32_t index;
	uint32_t cases;
	uint32_t passed = 0;
	uint32_t failed = 0;
	uint32_t reads = 0;
	uint32_t blocks = 0;
	uint32_t bytes = 0;
	uint32_t span = 0;
	uint32_t subrequests = 0;
	uint32_t maxObserved = 0;
	uint32_t foreign = 0;
	uint32_t fails = 0;
	uint32_t reason = GTA4L_EMMC_BLOCK_BREAKUP_REASON_NONE;
	uint32_t complete;
	uint32_t budget = 0;
	uint32_t writable;
	uint64_t wholeSize;
	OSBoolean *writableProperty;
	OSString *contentProperty;
	int check;
	uint8_t digest[32];

	bzero(digest, sizeof(digest));
	breakupWhole = nullptr;
	breakupBoot = nullptr;
	breakupWholeOpen = false;
	breakupBootOpen = false;
	IOLockLock(reportLock);
	breakupActive = false;
	breakupObservedSubrequests = 0;
	breakupObservedBlocks = 0;
	breakupObservedMax = 0;
	breakupObservedOrder = 0;
	breakupObservedForeign = 0;
	report.breakup_cases = gta4l_emmc_block_breakup_case_count();
	report.breakup_reason = GTA4L_EMMC_BLOCK_BREAKUP_REASON_MEDIA;
	report.breakup_capacity = capacityBlocks;
	report.breakup_segments = GTA4L_EMMC_BLOCK_BREAKUP_SEGMENTS;
	report.breakup_limit = GTA4L_EMMC_BLOCK_BREAKUP_READ_BLOCKS;
	IOLockUnlock(reportLock);

	while (waited < GTA4L_EMMC_BLOCK_MEDIA_WAIT_MS) {
		if (reportCancel) {
			breakupReportCancel();
			return;
		}
		wholeCount = 0;
		breakupWhole = findExactWholeMedia(&wholeCount);
		if (wholeCount > 1u) {
			breakupReportFailure(
			    GTA4L_EMMC_BLOCK_BREAKUP_REASON_MEDIA);
			return;
		}
		if ((breakupWhole != nullptr) && (wholeCount == 1u)) {
			break;
		}
		if (breakupWhole != nullptr) {
			breakupWhole->release();
			breakupWhole = nullptr;
		}
		IOSleep(GTA4L_EMMC_BLOCK_MEDIA_STEP_MS);
		waited += GTA4L_EMMC_BLOCK_MEDIA_STEP_MS;
	}
	if (breakupWhole == nullptr) {
		breakupReportFailure(GTA4L_EMMC_BLOCK_BREAKUP_REASON_MEDIA);
		return;
	}

	wholeSize = (uint64_t)capacityBlocks * GTA4L_EMMC_BLOCK_BYTES;
	writableProperty = OSDynamicCast(OSBoolean,
	    breakupWhole->getProperty(kIOMediaWritableKey));
	contentProperty = OSDynamicCast(OSString,
	    breakupWhole->getProperty(kIOMediaContentKey));
	writable = ((writableProperty != nullptr) &&
	    writableProperty->getValue()) ? 1u : 0u;
	copyContent(mediaContent, (contentProperty != nullptr) ?
	    contentProperty->getCStringNoCopy() : nullptr);
	IOLockLock(reportLock);
	report.media_valid = 1;
	report.whole = 1;
	report.base = 0;
	report.size = wholeSize;
	report.writable = writable;
	report.content = mediaContent;
	report.breakup_capacity = capacityBlocks;
	IOLockUnlock(reportLock);
	check = gta4l_emmc_block_media_check(0, wholeSize, capacityBlocks, 1,
	    (int)writable);
	if (check != 0) {
		breakupReportFailure(GTA4L_EMMC_BLOCK_BREAKUP_REASON_MEDIA);
		return;
	}
	if (!breakupWhole->open(this, 0, kIOStorageAccessReader)) {
		breakupReportFailure(GTA4L_EMMC_BLOCK_BREAKUP_REASON_OPEN);
		return;
	}
	breakupWholeOpen = true;
	breakupReadStart = gta4l_emmc_platform_counter();

	cases = gta4l_emmc_block_breakup_case_count();
	for (index = 0; index < cases; index++) {
		const struct gta4l_emmc_block_breakup_case *item =
		    gta4l_emmc_block_breakup_case_at(index);
		IOMedia *media = nullptr;
		IOMemoryDescriptor *descriptor;
		UInt64 actual = 0;
		uint64_t start = 0;
		uint64_t limit = 0;
		uint64_t mediaBase = 0;
		uint64_t firstBlock = 0;
		uint64_t endBlock = 0;
		uint32_t length = 0;
		uint32_t caseSpan = 0;
		uint32_t caseBlocks = 0;
		uint32_t caseSubrequests = 0;
		uint32_t caseMax = 0;
		uint32_t caseTag = index + 1u;
		uint32_t caseReason = GTA4L_EMMC_BLOCK_BREAKUP_REASON_NONE;
		uint32_t observedSubrequests = 0;
		uint32_t observedBlocks = 0;
		uint32_t observedMax = 0;
		uint32_t observedOrder = 0;
		uint32_t ok = 0;
		int32_t caseStatus = 0;
		uint64_t caseActual = 0;
		IOReturn status;

		bzero(digest, sizeof(digest));
		if (reportCancel) {
			breakupReportCancel();
			return;
		}
		if (breakupElapsedMs() >=
		    GTA4L_EMMC_BLOCK_BREAKUP_READ_BUDGET_MS) {
			budget = 1;
			break;
		}
		if (item == nullptr) {
			caseReason = GTA4L_EMMC_BLOCK_BREAKUP_REASON_ARG;
		} else {
			start = item->start;
			length = item->length;
			if ((length == 0u) ||
			    (length > GTA4L_EMMC_BLOCK_BREAKUP_MAX_BYTES)) {
				caseReason =
				    GTA4L_EMMC_BLOCK_BREAKUP_REASON_ARG;
			}
		}
		if ((item != nullptr) &&
		    (caseReason == GTA4L_EMMC_BLOCK_BREAKUP_REASON_NONE)) {
			if (item->target ==
			    GTA4L_EMMC_BLOCK_BREAKUP_TARGET_WHOLE) {
				media = breakupWhole;
				limit = wholeSize;
			} else if (item->target ==
			    GTA4L_EMMC_BLOCK_BREAKUP_TARGET_BOOT) {
				if (breakupBoot == nullptr) {
					uint32_t waitPart = 0;

					while (waitPart <
					    GTA4L_EMMC_BLOCK_BREAKUP_DEADLINE_MS) {
						if (reportCancel) {
							breakupReportCancel();
							return;
						}
						partCount = 0;
						breakupBoot = findPartitionMedia(
						    GTA4L_EMMC_BLOCK_PARTREAD_BOOT_BASE_BYTES,
						    GTA4L_EMMC_BLOCK_PARTREAD_BOOT_SIZE_BYTES,
						    &partCount);
						if (partCount > 1u) {
							breakupReportFailure(
							    GTA4L_EMMC_BLOCK_BREAKUP_REASON_PART);
							return;
						}
						if ((breakupBoot != nullptr) &&
						    (partCount == 1u)) {
							break;
						}
						if (breakupBoot != nullptr) {
							breakupBoot->release();
							breakupBoot = nullptr;
						}
						IOSleep(
						    GTA4L_EMMC_BLOCK_BREAKUP_STEP_MS);
						waitPart +=
						    GTA4L_EMMC_BLOCK_BREAKUP_STEP_MS;
					}
					if (breakupBoot == nullptr) {
						breakupReportFailure(
						    GTA4L_EMMC_BLOCK_BREAKUP_REASON_PART);
						return;
					}
					if (!breakupBoot->open(this, 0,
					    kIOStorageAccessReader)) {
						breakupReportFailure(
						    GTA4L_EMMC_BLOCK_BREAKUP_REASON_OPEN);
						return;
					}
					breakupBootOpen = true;
				}
				media = breakupBoot;
				limit =
				    GTA4L_EMMC_BLOCK_PARTREAD_BOOT_SIZE_BYTES;
				mediaBase =
				    GTA4L_EMMC_BLOCK_PARTREAD_BOOT_BASE_BYTES;
			} else {
				caseReason =
				    GTA4L_EMMC_BLOCK_BREAKUP_REASON_ARG;
			}
		}
		if (caseReason == GTA4L_EMMC_BLOCK_BREAKUP_REASON_NONE) {
			if ((start > limit) ||
			    ((uint64_t)length > limit - start)) {
				caseReason =
				    GTA4L_EMMC_BLOCK_BREAKUP_REASON_ARG;
			} else if (gta4l_emmc_block_breakup_geometry(start,
			    length, &caseSpan, &caseBlocks, &caseSubrequests,
			    &caseMax) != 0) {
				caseReason =
				    GTA4L_EMMC_BLOCK_BREAKUP_REASON_ARG;
			} else if ((caseSpan != item->span) ||
			    (caseBlocks != item->blocks) ||
			    (caseSubrequests != item->subrequests) ||
			    (caseMax != item->max_blocks)) {
				caseReason =
				    GTA4L_EMMC_BLOCK_BREAKUP_REASON_ARG;
			}
		}

		if (caseReason == GTA4L_EMMC_BLOCK_BREAKUP_REASON_NONE) {
			descriptor = IOMemoryDescriptor::withAddress(
			    breakupBuffer, length, kIODirectionIn);
			if (descriptor == nullptr) {
				caseReason =
				    GTA4L_EMMC_BLOCK_BREAKUP_REASON_DESC;
			} else {
				descriptor->setTag(caseTag);
				firstBlock = (mediaBase + start) /
				    GTA4L_EMMC_BLOCK_BREAKUP_SECTOR_BYTES;
				endBlock = firstBlock + caseBlocks;
				IOLockLock(reportLock);
				breakupActive = true;
				breakupActiveTag = caseTag;
				breakupActiveFirst = firstBlock;
				breakupActiveNext = firstBlock;
				breakupActiveEnd = endBlock;
				breakupActiveSubrequests = caseSubrequests;
				breakupActiveMax = caseMax;
				breakupObservedSubrequests = 0;
				breakupObservedBlocks = 0;
				breakupObservedMax = 0;
				breakupObservedOrder = 0;
				IOLockUnlock(reportLock);
				status = media->read(this, start,
				    descriptor, nullptr, &actual);
				IOLockLock(reportLock);
				breakupActive = false;
				observedSubrequests =
				    breakupObservedSubrequests;
				observedBlocks = breakupObservedBlocks;
				observedMax = breakupObservedMax;
				observedOrder = breakupObservedOrder;
				IOLockUnlock(reportLock);
				descriptor->release();
				reads++;
				span += caseSpan;
				blocks += caseSpan /
				    GTA4L_EMMC_BLOCK_BREAKUP_SECTOR_BYTES;
				bytes += length;
				subrequests += observedSubrequests;
				if (observedMax > maxObserved) {
					maxObserved = observedMax;
				}
				caseStatus = (int32_t)status;
				caseActual = actual;
				if (status != kIOReturnSuccess) {
					caseReason =
					    GTA4L_EMMC_BLOCK_BREAKUP_REASON_READ;
					fails++;
				} else if (actual != length) {
					caseReason =
					    GTA4L_EMMC_BLOCK_BREAKUP_REASON_SHORT;
					fails++;
				} else {
					gta4l_emmc_block_sha256(
					    breakupBuffer, length, digest);
					if (memcmp(digest, item->expected,
					    sizeof(digest)) != 0) {
						caseReason =
						    GTA4L_EMMC_BLOCK_BREAKUP_REASON_HASH;
					} else if (observedOrder != 0) {
						caseReason =
						    GTA4L_EMMC_BLOCK_BREAKUP_REASON_ORDER;
					} else if ((observedSubrequests !=
					    caseSubrequests) ||
					    (observedBlocks != caseBlocks) ||
					    (observedMax != caseMax)) {
						caseReason =
						    GTA4L_EMMC_BLOCK_BREAKUP_REASON_SPLIT;
					} else {
						ok = 1;
					}
				}
			}
		}

		if (caseReason == GTA4L_EMMC_BLOCK_BREAKUP_REASON_NONE) {
			passed++;
		} else {
			failed++;
			if (reason == GTA4L_EMMC_BLOCK_BREAKUP_REASON_NONE) {
				reason = caseReason;
				IOLockLock(reportLock);
				report.breakup_fail_index = index;
				report.breakup_fail_reason = caseReason;
				report.breakup_fail_status = caseStatus;
				report.breakup_fail_actual = caseActual;
				report.breakup_fail_target =
				    (item != nullptr) ? item->target : 0u;
				report.breakup_fail_start = start;
				report.breakup_fail_length = length;
				report.breakup_fail_span = caseSpan;
				report.breakup_fail_subrequests =
				    observedSubrequests;
				report.breakup_fail_blocks = observedBlocks;
				report.breakup_fail_max = observedMax;
				memcpy(report.breakup_fail_digest, digest,
				    sizeof(report.breakup_fail_digest));
				IOLockUnlock(reportLock);
			}
		}
		IOLockLock(reportLock);
		report.breakup_passed = passed;
		report.breakup_failed = failed;
		report.breakup_reads = reads;
		report.breakup_blocks = blocks;
		report.breakup_bytes = bytes;
		report.breakup_span = span;
		report.breakup_subrequests = subrequests;
		report.breakup_max = maxObserved;
		report.breakup_fails = fails;
		report.breakup_last_index = index;
		report.breakup_last_target =
		    (item != nullptr) ? item->target : 0u;
		report.breakup_last_start = start;
		report.breakup_last_length = length;
		report.breakup_last_span = caseSpan;
		report.breakup_last_status = caseStatus;
		report.breakup_last_actual = caseActual;
		report.breakup_last_subrequests = observedSubrequests;
		report.breakup_last_blocks = observedBlocks;
		report.breakup_last_max = observedMax;
		if (ok != 0) {
			memcpy(report.breakup_last_digest, digest,
			    sizeof(report.breakup_last_digest));
		} else {
			bzero(report.breakup_last_digest,
			    sizeof(report.breakup_last_digest));
		}
		IOLockUnlock(reportLock);
	}

	if (reportCancel) {
		breakupReportCancel();
		return;
	}

	IOLockLock(reportLock);
	foreign = breakupObservedForeign;
	report.breakup_cases = cases;
	report.breakup_passed = passed;
	report.breakup_failed = failed;
	report.breakup_reason = (reason !=
	    GTA4L_EMMC_BLOCK_BREAKUP_REASON_NONE) ? reason :
	    ((foreign != 0) ? GTA4L_EMMC_BLOCK_BREAKUP_REASON_FOREIGN :
	    ((budget != 0) ? GTA4L_EMMC_BLOCK_BREAKUP_REASON_BUDGET :
	    GTA4L_EMMC_BLOCK_BREAKUP_REASON_NONE));
	report.breakup_reads = reads;
	report.breakup_blocks = blocks;
	report.breakup_bytes = bytes;
	report.breakup_span = span;
	report.breakup_subrequests = subrequests;
	report.breakup_max = maxObserved;
	report.breakup_foreign = foreign;
	report.breakup_fails = fails;
	if (budget != 0) {
		report.breakup_budget = 1;
	}
	complete = ((report.breakup_cases != 0u) &&
	    (report.breakup_passed == report.breakup_cases) &&
	    (report.breakup_failed == 0u) &&
	    (report.breakup_reason == GTA4L_EMMC_BLOCK_BREAKUP_REASON_NONE) &&
	    (report.breakup_cancel == 0u) &&
	    (report.breakup_budget == 0u) &&
	    (report.breakup_media == 0u) &&
	    (report.breakup_part == 0u) &&
	    (report.breakup_foreign == 0u) &&
	    (report.breakup_limit ==
	    GTA4L_EMMC_BLOCK_BREAKUP_READ_BLOCKS) &&
	    (report.breakup_segments ==
	    GTA4L_EMMC_BLOCK_BREAKUP_SEGMENTS)) ? 1u : 0u;
	report.breakup_complete = complete;
	IOLockUnlock(reportLock);
	releaseBreakupMedia();
	panicWithReport();
}

void
Gta4lEmmcBlock::runSweep()
{
	uint32_t wholeCount = 0;
	uint32_t partCount = 0;
	uint32_t waited = 0;
	uint32_t index;
	uint32_t cases;
	uint32_t passed = 0;
	uint32_t failed = 0;
	uint32_t reads = 0;
	uint32_t blocks = 0;
	uint32_t bytes = 0;
	uint32_t span = 0;
	uint32_t subrequests = 0;
	uint32_t maxObserved = 0;
	uint32_t foreign = 0;
	uint32_t fails = 0;
	uint32_t refs = 0;
	uint32_t refbytes = 0;
	uint32_t anchorMatched = 0;
	uint32_t mismatches = 0;
	uint32_t reason = GTA4L_EMMC_BLOCK_SWEEP_REASON_NONE;
	uint32_t complete;
	uint32_t budget = 0;
	uint32_t tableValid = 1;
	uint32_t writable;
	uint32_t bootBlocks;
	uint64_t wholeSize;
	uint64_t bootSize;
	uint64_t tableStart;
	OSBoolean *writableProperty;
	OSString *contentProperty;
	OSNumber *bootSizeProperty;
	int check;
	uint8_t digest[32];
	uint8_t refdigest[32];

	bzero(digest, sizeof(digest));
	bzero(refdigest, sizeof(refdigest));
	sweepWhole = nullptr;
	sweepBoot = nullptr;
	sweepWholeOpen = false;
	sweepBootOpen = false;
	IOLockLock(reportLock);
	sweepActive = false;
	sweepObservedSubrequests = 0;
	sweepObservedBlocks = 0;
	sweepObservedMax = 0;
	sweepObservedOrder = 0;
	sweepObservedForeign = 0;
	report.sweep = 1;
	report.sweep_cases = gta4l_emmc_block_sweep_case_count();
	report.sweep_reason = GTA4L_EMMC_BLOCK_SWEEP_REASON_MEDIA;
	report.sweep_capacity = capacityBlocks;
	report.sweep_segments = GTA4L_EMMC_BLOCK_SWEEP_SEGMENTS;
	report.sweep_limit = GTA4L_EMMC_BLOCK_SWEEP_READ_BLOCKS;
	IOLockUnlock(reportLock);

	while (waited < GTA4L_EMMC_BLOCK_MEDIA_WAIT_MS) {
		if (reportCancel) {
			sweepReportCancel();
			return;
		}
		wholeCount = 0;
		sweepWhole = findExactWholeMedia(&wholeCount);
		if (wholeCount > 1u) {
			sweepReportFailure(
			    GTA4L_EMMC_BLOCK_SWEEP_REASON_MEDIA);
			return;
		}
		if ((sweepWhole != nullptr) && (wholeCount == 1u)) {
			break;
		}
		if (sweepWhole != nullptr) {
			sweepWhole->release();
			sweepWhole = nullptr;
		}
		IOSleep(GTA4L_EMMC_BLOCK_MEDIA_STEP_MS);
		waited += GTA4L_EMMC_BLOCK_MEDIA_STEP_MS;
	}
	if (sweepWhole == nullptr) {
		sweepReportFailure(GTA4L_EMMC_BLOCK_SWEEP_REASON_MEDIA);
		return;
	}

	wholeSize = (uint64_t)capacityBlocks * GTA4L_EMMC_BLOCK_BYTES;
	writableProperty = OSDynamicCast(OSBoolean,
	    sweepWhole->getProperty(kIOMediaWritableKey));
	contentProperty = OSDynamicCast(OSString,
	    sweepWhole->getProperty(kIOMediaContentKey));
	writable = ((writableProperty != nullptr) &&
	    writableProperty->getValue()) ? 1u : 0u;
	copyContent(mediaContent, (contentProperty != nullptr) ?
	    contentProperty->getCStringNoCopy() : nullptr);
	IOLockLock(reportLock);
	report.media_valid = 1;
	report.whole = 1;
	report.base = 0;
	report.size = wholeSize;
	report.writable = writable;
	report.content = mediaContent;
	report.sweep_capacity = capacityBlocks;
	IOLockUnlock(reportLock);
	check = gta4l_emmc_block_media_check(0, wholeSize, capacityBlocks, 1,
	    (int)writable);
	if (check != 0) {
		sweepReportFailure(GTA4L_EMMC_BLOCK_SWEEP_REASON_MEDIA);
		return;
	}
	if (!sweepWhole->open(this, 0, kIOStorageAccessReader)) {
		sweepReportFailure(GTA4L_EMMC_BLOCK_SWEEP_REASON_OPEN);
		return;
	}
	sweepWholeOpen = true;

	waited = 0;
	while (waited < GTA4L_EMMC_BLOCK_SWEEP_DEADLINE_MS) {
		if (reportCancel) {
			sweepReportCancel();
			return;
		}
		partCount = 0;
		sweepBoot = findPartitionMedia(
		    GTA4L_EMMC_BLOCK_PARTREAD_BOOT_BASE_BYTES,
		    GTA4L_EMMC_BLOCK_PARTREAD_BOOT_SIZE_BYTES, &partCount);
		if (partCount > 1u) {
			sweepReportFailure(
			    GTA4L_EMMC_BLOCK_SWEEP_REASON_PART);
			return;
		}
		if ((sweepBoot != nullptr) && (partCount == 1u)) {
			break;
		}
		if (sweepBoot != nullptr) {
			sweepBoot->release();
			sweepBoot = nullptr;
		}
		IOSleep(GTA4L_EMMC_BLOCK_SWEEP_STEP_MS);
		waited += GTA4L_EMMC_BLOCK_SWEEP_STEP_MS;
	}
	if (sweepBoot == nullptr) {
		sweepReportFailure(GTA4L_EMMC_BLOCK_SWEEP_REASON_PART);
		return;
	}
	bootSizeProperty = OSDynamicCast(OSNumber,
	    sweepBoot->getProperty(kIOMediaSizeKey));
	if (bootSizeProperty == nullptr) {
		sweepReportFailure(GTA4L_EMMC_BLOCK_SWEEP_REASON_PART);
		return;
	}
	bootSize = bootSizeProperty->unsigned64BitValue();
	if ((bootSize != GTA4L_EMMC_BLOCK_PARTREAD_BOOT_SIZE_BYTES) ||
	    ((bootSize % GTA4L_EMMC_BLOCK_SWEEP_SECTOR_BYTES) != 0u) ||
	    ((bootSize / GTA4L_EMMC_BLOCK_SWEEP_SECTOR_BYTES) >
	    (uint64_t)0xffffffffu)) {
		sweepReportFailure(GTA4L_EMMC_BLOCK_SWEEP_REASON_PART);
		return;
	}
	bootBlocks = (uint32_t)(bootSize /
	    GTA4L_EMMC_BLOCK_SWEEP_SECTOR_BYTES);
	if (bootBlocks != (uint32_t)
	    (GTA4L_EMMC_BLOCK_PARTREAD_BOOT_SIZE_BYTES /
	    GTA4L_EMMC_BLOCK_SWEEP_SECTOR_BYTES)) {
		sweepReportFailure(GTA4L_EMMC_BLOCK_SWEEP_REASON_PART);
		return;
	}
	if (!sweepBoot->open(this, 0, kIOStorageAccessReader)) {
		sweepReportFailure(GTA4L_EMMC_BLOCK_SWEEP_REASON_OPEN);
		return;
	}
	sweepBootOpen = true;

	cases = gta4l_emmc_block_sweep_case_count();
	for (index = 0; index < cases; index++) {
		const struct gta4l_emmc_block_sweep_case *item =
		    gta4l_emmc_block_sweep_case_at(index);
		uint32_t caseReason = GTA4L_EMMC_BLOCK_SWEEP_REASON_NONE;

		tableStart = 0;
		if (item == nullptr) {
			caseReason = GTA4L_EMMC_BLOCK_SWEEP_REASON_ARG;
		} else if (item->runtime != 0u) {
			uint64_t startBlock = 0;

			if ((index <
			    GTA4L_EMMC_BLOCK_SWEEP_ANCHOR_CASES) ||
			    (gta4l_emmc_block_sweep_derive(
			    index - GTA4L_EMMC_BLOCK_SWEEP_ANCHOR_CASES,
			    item->blocks, bootBlocks, &startBlock) != 0)) {
				caseReason =
				    GTA4L_EMMC_BLOCK_SWEEP_REASON_ARG;
			} else {
				tableStart = startBlock *
				    GTA4L_EMMC_BLOCK_SWEEP_SECTOR_BYTES;
			}
		} else {
			tableStart = item->start;
		}
		if ((caseReason ==
		    GTA4L_EMMC_BLOCK_SWEEP_REASON_NONE) &&
		    (gta4l_emmc_block_sweep_validate(item, tableStart,
		    bootBlocks, GTA4L_EMMC_BLOCK_PARTREAD_BOOT_BASE_BYTES)
		    != 0)) {
			caseReason = GTA4L_EMMC_BLOCK_SWEEP_REASON_ARG;
		}
		if (caseReason != GTA4L_EMMC_BLOCK_SWEEP_REASON_NONE) {
			tableValid = 0;
			failed = 1;
			reason = GTA4L_EMMC_BLOCK_SWEEP_REASON_ARG;
			IOLockLock(reportLock);
			report.sweep_fail_index = index;
			report.sweep_fail_reason =
			    GTA4L_EMMC_BLOCK_SWEEP_REASON_ARG;
			report.sweep_fail_target =
			    (item != nullptr) ? item->target : 0u;
			report.sweep_fail_start = tableStart;
			report.sweep_fail_length =
			    (item != nullptr) ? item->length : 0u;
			report.sweep_fail_span =
			    (item != nullptr) ? item->span : 0u;
			IOLockUnlock(reportLock);
			break;
		}
	}
	if (tableValid != 0u) {
		sweepReadStart = gta4l_emmc_platform_counter();
	}

	for (index = 0; (tableValid != 0u) && (index < cases); index++) {
		const struct gta4l_emmc_block_sweep_case *item =
		    gta4l_emmc_block_sweep_case_at(index);
		IOMemoryDescriptor *descriptor;
		UInt64 actual = 0;
		uint64_t start = 0;
		uint64_t firstBlock = 0;
		uint64_t endBlock = 0;
		uint32_t length = 0;
		uint32_t caseTag = index + 1u;
		uint32_t caseReason = GTA4L_EMMC_BLOCK_SWEEP_REASON_NONE;
		uint32_t observedSubrequests = 0;
		uint32_t observedBlocks = 0;
		uint32_t observedMax = 0;
		uint32_t observedOrder = 0;
		uint32_t ok = 0;
		uint32_t caseHashed = 0;
		uint32_t caseRef = 0;
		uint32_t caseRefbytes = 0;
		int32_t caseRefstatus = 0;
		uint32_t caseMvalid = 0;
		uint32_t caseMismatch = 0;
		uint32_t refBytes = 0;
		int32_t refStatus = 0;
		int32_t caseStatus = 0;
		uint64_t caseActual = 0;
		uint32_t mismatchOffset;
		IOReturn status;

		bzero(digest, sizeof(digest));
		bzero(refdigest, sizeof(refdigest));
		if (reportCancel) {
			sweepReportCancel();
			return;
		}
		if (sweepElapsedMs() >=
		    GTA4L_EMMC_BLOCK_SWEEP_READ_BUDGET_MS) {
			budget = 1;
			break;
		}
		if (item == nullptr) {
			caseReason = GTA4L_EMMC_BLOCK_SWEEP_REASON_ARG;
		} else {
			start = item->start;
			length = item->length;
			if (item->runtime != 0u) {
				uint64_t startBlock = 0;

				if ((index <
				    GTA4L_EMMC_BLOCK_SWEEP_ANCHOR_CASES) ||
				    (gta4l_emmc_block_sweep_derive(
				    index -
				    GTA4L_EMMC_BLOCK_SWEEP_ANCHOR_CASES,
				    item->blocks, bootBlocks,
				    &startBlock) != 0)) {
					caseReason =
					    GTA4L_EMMC_BLOCK_SWEEP_REASON_ARG;
				} else {
					start = startBlock *
					    GTA4L_EMMC_BLOCK_SWEEP_SECTOR_BYTES;
				}
			}
			if ((caseReason ==
			    GTA4L_EMMC_BLOCK_SWEEP_REASON_NONE) &&
			    (gta4l_emmc_block_sweep_validate(item, start,
			    bootBlocks,
			    GTA4L_EMMC_BLOCK_PARTREAD_BOOT_BASE_BYTES)
			    != 0)) {
				caseReason =
				    GTA4L_EMMC_BLOCK_SWEEP_REASON_ARG;
			}
		}
		if (caseReason == GTA4L_EMMC_BLOCK_SWEEP_REASON_NONE) {
			firstBlock = (GTA4L_EMMC_BLOCK_PARTREAD_BOOT_BASE_BYTES +
			    start) / GTA4L_EMMC_BLOCK_SWEEP_SECTOR_BYTES;
			if (readSweepReference(firstBlock, item->blocks,
			    &refBytes, &refStatus) != 0) {
				caseReason =
				    GTA4L_EMMC_BLOCK_SWEEP_REASON_REF;
				caseRefbytes = refBytes;
				caseRefstatus = refStatus;
				refbytes += refBytes;
			} else if (refBytes !=
			    item->blocks * GTA4L_EMMC_BLOCK_BYTES) {
				caseReason =
				    GTA4L_EMMC_BLOCK_SWEEP_REASON_REF;
				caseRefbytes = refBytes;
				caseRefstatus = 0;
				refbytes += refBytes;
			} else {
				refs++;
				refbytes += refBytes;
				caseRef = 1;
				caseRefbytes = refBytes;
				caseRefstatus = 0;
			}
		}
		if (caseReason == GTA4L_EMMC_BLOCK_SWEEP_REASON_NONE) {
			descriptor = IOMemoryDescriptor::withAddress(
			    sweepBuffer, length, kIODirectionIn);
			if (descriptor == nullptr) {
				caseReason =
				    GTA4L_EMMC_BLOCK_SWEEP_REASON_DESC;
			} else {
				descriptor->setTag(caseTag);
				endBlock = firstBlock + item->blocks;
				IOLockLock(reportLock);
				sweepActive = true;
				sweepActiveTag = caseTag;
				sweepActiveFirst = firstBlock;
				sweepActiveNext = firstBlock;
				sweepActiveEnd = endBlock;
				sweepActiveSubrequests = item->subrequests;
				sweepActiveMax = item->max_blocks;
				sweepObservedSubrequests = 0;
				sweepObservedBlocks = 0;
				sweepObservedMax = 0;
				sweepObservedOrder = 0;
				IOLockUnlock(reportLock);
				status = sweepBoot->read(this, start,
				    descriptor, nullptr, &actual);
				IOLockLock(reportLock);
				sweepActive = false;
				observedSubrequests =
				    sweepObservedSubrequests;
				observedBlocks = sweepObservedBlocks;
				observedMax = sweepObservedMax;
				observedOrder = sweepObservedOrder;
				IOLockUnlock(reportLock);
				descriptor->release();
				reads++;
				span += item->span;
				blocks += item->blocks;
				bytes += length;
				subrequests += observedSubrequests;
				if (observedMax > maxObserved) {
					maxObserved = observedMax;
				}
				caseStatus = (int32_t)status;
				caseActual = actual;
				if (status != kIOReturnSuccess) {
					caseReason =
					    GTA4L_EMMC_BLOCK_SWEEP_REASON_READ;
					fails++;
				} else if (actual != length) {
					caseReason =
					    GTA4L_EMMC_BLOCK_SWEEP_REASON_SHORT;
					fails++;
				} else {
					gta4l_emmc_block_sha256(sweepBuffer,
					    length, digest);
					gta4l_emmc_block_sha256(
					    sweepReference, length, refdigest);
					caseHashed = 1;
					if (memcmp(sweepBuffer,
					    sweepReference, length) != 0) {
						mismatchOffset = 0;
						while ((mismatchOffset < length) &&
						    (sweepBuffer[mismatchOffset] ==
						    sweepReference[mismatchOffset])) {
							mismatchOffset++;
						}
						caseMvalid = 1;
						caseMismatch = mismatchOffset;
						caseReason =
						    GTA4L_EMMC_BLOCK_SWEEP_REASON_MISMATCH;
						mismatches++;
					} else if (item->runtime == 0u) {
						if (memcmp(digest,
						    item->expected,
						    sizeof(digest)) != 0) {
							caseReason =
							    GTA4L_EMMC_BLOCK_SWEEP_REASON_HASH;
						} else {
							anchorMatched++;
						}
					}
					if (caseReason ==
					    GTA4L_EMMC_BLOCK_SWEEP_REASON_NONE) {
						if (observedOrder != 0) {
							caseReason =
							    GTA4L_EMMC_BLOCK_SWEEP_REASON_ORDER;
						} else if (
						    (observedSubrequests !=
						    item->subrequests) ||
						    (observedBlocks !=
						    item->blocks) ||
						    (observedMax !=
						    item->max_blocks)) {
							caseReason =
							    GTA4L_EMMC_BLOCK_SWEEP_REASON_SPLIT;
						} else {
							ok = 1;
						}
					}
				}
			}
		}

		if (caseReason == GTA4L_EMMC_BLOCK_SWEEP_REASON_NONE) {
			passed++;
		} else {
			failed++;
			if (reason ==
			    GTA4L_EMMC_BLOCK_SWEEP_REASON_NONE) {
				reason = caseReason;
				IOLockLock(reportLock);
				report.sweep_fail_index = index;
				report.sweep_fail_reason = caseReason;
				report.sweep_fail_status = caseStatus;
				report.sweep_fail_actual = caseActual;
				report.sweep_fail_target =
				    (item != nullptr) ? item->target : 0u;
				report.sweep_fail_start = start;
				report.sweep_fail_length = length;
				report.sweep_fail_span =
				    (item != nullptr) ? item->span : 0u;
				report.sweep_fail_subrequests =
				    observedSubrequests;
				report.sweep_fail_blocks = observedBlocks;
				report.sweep_fail_max = observedMax;
				report.sweep_fail_ref = caseRef;
				report.sweep_fail_refbytes = caseRefbytes;
				report.sweep_fail_refstatus = caseRefstatus;
				report.sweep_fail_mvalid = caseMvalid;
				report.sweep_fail_mismatch = caseMismatch;
				if (caseHashed != 0) {
					memcpy(report.sweep_fail_digest,
					    digest,
					    sizeof(report.sweep_fail_digest));
					memcpy(report.sweep_fail_refdigest,
					    refdigest,
					    sizeof(report.sweep_fail_refdigest));
				}
				IOLockUnlock(reportLock);
			}
		}
		IOLockLock(reportLock);
		report.sweep_passed = passed;
		report.sweep_failed = failed;
		report.sweep_reads = reads;
		report.sweep_blocks = blocks;
		report.sweep_bytes = bytes;
		report.sweep_span = span;
		report.sweep_subrequests = subrequests;
		report.sweep_max = maxObserved;
		report.sweep_fails = fails;
		report.sweep_refs = refs;
		report.sweep_refbytes = refbytes;
		report.sweep_anchor = (anchorMatched ==
		    GTA4L_EMMC_BLOCK_SWEEP_ANCHOR_CASES) ? 1u : 0u;
		report.sweep_mismatches = mismatches;
		report.sweep_last_index = index;
		report.sweep_last_target =
		    (item != nullptr) ? item->target : 0u;
		report.sweep_last_start = start;
		report.sweep_last_length = length;
		report.sweep_last_span =
		    (item != nullptr) ? item->span : 0u;
		report.sweep_last_status = caseStatus;
		report.sweep_last_actual = caseActual;
		report.sweep_last_subrequests = observedSubrequests;
		report.sweep_last_blocks = observedBlocks;
		report.sweep_last_max = observedMax;
		report.sweep_last_ref = caseRef;
		report.sweep_last_refbytes = caseRefbytes;
		report.sweep_last_refstatus = caseRefstatus;
		report.sweep_last_mvalid = caseMvalid;
		report.sweep_last_mismatch = caseMismatch;
		if (ok != 0) {
			memcpy(report.sweep_last_digest, digest,
			    sizeof(report.sweep_last_digest));
			memcpy(report.sweep_last_refdigest, refdigest,
			    sizeof(report.sweep_last_refdigest));
		} else {
			bzero(report.sweep_last_digest,
			    sizeof(report.sweep_last_digest));
			bzero(report.sweep_last_refdigest,
			    sizeof(report.sweep_last_refdigest));
		}
		IOLockUnlock(reportLock);
		if ((caseReason == GTA4L_EMMC_BLOCK_SWEEP_REASON_ARG) ||
		    (caseReason == GTA4L_EMMC_BLOCK_SWEEP_REASON_REF) ||
		    (caseReason == GTA4L_EMMC_BLOCK_SWEEP_REASON_HASH)) {
			break;
		}
	}

	if (reportCancel) {
		sweepReportCancel();
		return;
	}

	IOLockLock(reportLock);
	foreign = sweepObservedForeign;
	report.sweep_cases = cases;
	report.sweep_passed = passed;
	report.sweep_failed = failed;
	report.sweep_reason = (reason !=
	    GTA4L_EMMC_BLOCK_SWEEP_REASON_NONE) ? reason :
	    ((foreign != 0) ? GTA4L_EMMC_BLOCK_SWEEP_REASON_FOREIGN :
	    ((budget != 0) ? GTA4L_EMMC_BLOCK_SWEEP_REASON_BUDGET :
	    GTA4L_EMMC_BLOCK_SWEEP_REASON_NONE));
	report.sweep_reads = reads;
	report.sweep_blocks = blocks;
	report.sweep_bytes = bytes;
	report.sweep_span = span;
	report.sweep_subrequests = subrequests;
	report.sweep_max = maxObserved;
	report.sweep_foreign = foreign;
	report.sweep_fails = fails;
	report.sweep_refs = refs;
	report.sweep_refbytes = refbytes;
	report.sweep_anchor = (anchorMatched ==
	    GTA4L_EMMC_BLOCK_SWEEP_ANCHOR_CASES) ? 1u : 0u;
	report.sweep_mismatches = mismatches;
	if (budget != 0) {
		report.sweep_budget = 1;
	}
	complete = ((report.sweep_cases ==
	    GTA4L_EMMC_BLOCK_SWEEP_CASES) &&
	    (report.sweep_passed == report.sweep_cases) &&
	    (report.sweep_failed == 0u) &&
	    (report.sweep_reason ==
	    GTA4L_EMMC_BLOCK_SWEEP_REASON_NONE) &&
	    (report.sweep_reads == report.sweep_cases) &&
	    (report.sweep_refs == report.sweep_cases) &&
	    (report.sweep_refbytes == report.sweep_bytes) &&
	    (report.sweep_span == report.sweep_bytes) &&
	    (report.sweep_blocks ==
	    (report.sweep_bytes / GTA4L_EMMC_BLOCK_SWEEP_SECTOR_BYTES)) &&
	    (report.sweep_subrequests == 13u) &&
	    (report.sweep_max == 8u) &&
	    (report.sweep_foreign == 0u) &&
	    (report.sweep_fails == 0u) &&
	    (report.sweep_cancel == 0u) &&
	    (report.sweep_budget == 0u) &&
	    (report.sweep_media == 0u) &&
	    (report.sweep_part == 0u) &&
	    (report.sweep_anchor == 1u) &&
	    (report.sweep_mismatches == 0u) &&
	    (report.sweep_limit ==
	    GTA4L_EMMC_BLOCK_SWEEP_READ_BLOCKS) &&
	    (report.sweep_segments ==
	    GTA4L_EMMC_BLOCK_SWEEP_SEGMENTS)) ? 1u : 0u;
	report.sweep_complete = complete;
	IOLockUnlock(reportLock);
	releaseSweepMedia();
	panicWithReport();
}

void
Gta4lEmmcBlock::runConsume()
{
	uint32_t wholeCount = 0;
	uint32_t partCount = 0;
	uint32_t waited = 0;
	uint32_t reason = GTA4L_EMMC_BLOCK_CONSUME_REASON_NONE;
	uint32_t complete;
	uint32_t writable;
	uint32_t attempted;
	uint32_t observedSubrequests = 0;
	uint32_t observedBlocks = 0;
	uint32_t observedMax = 0;
	uint32_t observedOrder = 0;
	uint32_t observedForeign = 0;
	uint32_t creditedC18 = 0;
	uint32_t creditedC18b = 0;
	uint32_t creditedStops = 0;
	uint64_t wholeSize;
	uint64_t bootSize;
	uint64_t firstBlock;
	uint64_t caseActual = 0;
	int32_t caseStatus = 0;
	OSBoolean *writableProperty;
	OSBoolean *bootWritableProperty;
	OSString *contentProperty;
	OSNumber *bootSizeProperty;
	struct gta4l_emmc_consume_result result;
	int check;

	consumeWhole = nullptr;
	consumeBoot = nullptr;
	consumeClient = nullptr;
	consumeWholeOpen = false;
	consumeBootOpen = false;
	bzero(&result, sizeof(result));
	IOLockLock(reportLock);
	consumeActive = false;
	consumeInFlight = false;
	consumeObservedSubrequests = 0;
	consumeObservedBlocks = 0;
	consumeObservedMax = 0;
	consumeObservedOrder = 0;
	consumeObservedForeign = 0;
	consumeCreditedC18 = 0;
	consumeCreditedC18b = 0;
	consumeCreditedStops = 0;
	report.consume = 1;
	report.consume_cases = GTA4L_EMMC_BLOCK_CONSUME_CASES;
	report.consume_complete = 0;
	report.consume_reason = GTA4L_EMMC_BLOCK_CONSUME_REASON_MEDIA;
	report.consume_limit = GTA4L_EMMC_BLOCK_CONSUME_MAX_BLOCKS;
	report.consume_segments = GTA4L_EMMC_BLOCK_CONSUME_SEGMENTS;
	report.consume_capacity = capacityBlocks;
	IOLockUnlock(reportLock);

	while (waited < GTA4L_EMMC_BLOCK_MEDIA_WAIT_MS) {
		if (reportCancel) {
			consumeReportCancel();
			return;
		}
		wholeCount = 0;
		consumeWhole = findExactWholeMedia(&wholeCount);
		if (wholeCount > 1u) {
			consumeReportFailure(
			    GTA4L_EMMC_BLOCK_CONSUME_REASON_MEDIA);
			return;
		}
		if ((consumeWhole != nullptr) && (wholeCount == 1u)) {
			break;
		}
		if (consumeWhole != nullptr) {
			consumeWhole->release();
			consumeWhole = nullptr;
		}
		IOSleep(GTA4L_EMMC_BLOCK_MEDIA_STEP_MS);
		waited += GTA4L_EMMC_BLOCK_MEDIA_STEP_MS;
	}
	if (consumeWhole == nullptr) {
		consumeReportFailure(GTA4L_EMMC_BLOCK_CONSUME_REASON_MEDIA);
		return;
	}

	wholeSize = (uint64_t)capacityBlocks * GTA4L_EMMC_BLOCK_BYTES;
	writableProperty = OSDynamicCast(OSBoolean,
	    consumeWhole->getProperty(kIOMediaWritableKey));
	contentProperty = OSDynamicCast(OSString,
	    consumeWhole->getProperty(kIOMediaContentKey));
	writable = ((writableProperty != nullptr) &&
	    writableProperty->getValue()) ? 1u : 0u;
	copyContent(mediaContent, (contentProperty != nullptr) ?
	    contentProperty->getCStringNoCopy() : nullptr);
	IOLockLock(reportLock);
	report.media_valid = 1;
	report.whole = 1;
	report.base = 0;
	report.size = wholeSize;
	report.writable = writable;
	report.content = mediaContent;
	IOLockUnlock(reportLock);
	check = gta4l_emmc_block_media_check(0, wholeSize, capacityBlocks, 1,
	    (int)writable);
	if (check != 0) {
		consumeReportFailure(GTA4L_EMMC_BLOCK_CONSUME_REASON_MEDIA);
		return;
	}
	if (!consumeWhole->open(this, 0, kIOStorageAccessReader)) {
		consumeReportFailure(GTA4L_EMMC_BLOCK_CONSUME_REASON_OPEN);
		return;
	}
	consumeWholeOpen = true;

	waited = 0;
	while (waited < GTA4L_EMMC_BLOCK_CONSUME_DEADLINE_MS) {
		if (reportCancel) {
			consumeReportCancel();
			return;
		}
		partCount = 0;
		consumeBoot = findPartitionMedia(
		    GTA4L_EMMC_BLOCK_PARTREAD_BOOT_BASE_BYTES,
		    GTA4L_EMMC_BLOCK_PARTREAD_BOOT_SIZE_BYTES, &partCount);
		if (partCount > 1u) {
			consumeReportFailure(
			    GTA4L_EMMC_BLOCK_CONSUME_REASON_PART);
			return;
		}
		if ((consumeBoot != nullptr) && (partCount == 1u)) {
			break;
		}
		if (consumeBoot != nullptr) {
			consumeBoot->release();
			consumeBoot = nullptr;
		}
		IOSleep(GTA4L_EMMC_BLOCK_CONSUME_STEP_MS);
		waited += GTA4L_EMMC_BLOCK_CONSUME_STEP_MS;
	}
	if (consumeBoot == nullptr) {
		consumeReportFailure(GTA4L_EMMC_BLOCK_CONSUME_REASON_PART);
		return;
	}
	bootSizeProperty = OSDynamicCast(OSNumber,
	    consumeBoot->getProperty(kIOMediaSizeKey));
	if (bootSizeProperty == nullptr) {
		consumeReportFailure(GTA4L_EMMC_BLOCK_CONSUME_REASON_PART);
		return;
	}
	bootSize = bootSizeProperty->unsigned64BitValue();
	if (bootSize != GTA4L_EMMC_BLOCK_PARTREAD_BOOT_SIZE_BYTES) {
		consumeReportFailure(GTA4L_EMMC_BLOCK_CONSUME_REASON_PART);
		return;
	}
	bootWritableProperty = OSDynamicCast(OSBoolean,
	    consumeBoot->getProperty(kIOMediaWritableKey));
	if ((bootWritableProperty == nullptr) ||
	    bootWritableProperty->getValue()) {
		consumeReportFailure(GTA4L_EMMC_BLOCK_CONSUME_REASON_PART);
		return;
	}
	if (gta4l_emmc_block_consume_validate(0,
	    GTA4L_EMMC_BLOCK_CONSUME_CASE_BYTES, bootSize) != 0) {
		consumeReportFailure(GTA4L_EMMC_BLOCK_CONSUME_REASON_ARG);
		return;
	}
	if (reportCancel) {
		consumeReportCancel();
		return;
	}
	consumeReadStart = gta4l_emmc_platform_counter();

#ifdef GTA4L_EMMC_BLOCK_HOST_TEST
	if (gta4l_test.consume_client_alloc_fail != 0) {
		consumeClient = nullptr;
	} else {
		consumeClient = new Gta4lEmmcConsumer();
	}
#else
	consumeClient = new Gta4lEmmcConsumer();
#endif
	if (consumeClient == nullptr) {
		consumeReportFailure(GTA4L_EMMC_BLOCK_CONSUME_REASON_CLIENT);
		return;
	}
	if (!consumeClient->init()) {
		consumeClient->release();
		consumeClient = nullptr;
		consumeReportFailure(GTA4L_EMMC_BLOCK_CONSUME_REASON_CLIENT);
		return;
	}
	IOLockLock(reportLock);
	report.consume_client = 1;
	IOLockUnlock(reportLock);
	if (!consumeBoot->open(consumeClient, 0,
	    kIOStorageAccessReader)) {
		consumeReportFailure(GTA4L_EMMC_BLOCK_CONSUME_REASON_OPEN);
		return;
	}
	consumeBootOpen = true;
	IOLockLock(reportLock);
	report.consume_open = 1;
	IOLockUnlock(reportLock);
	if (reportCancel) {
		consumeReportCancel();
		return;
	}
	if (consumeElapsedMs() >=
	    GTA4L_EMMC_BLOCK_CONSUME_READ_MS) {
		consumeReportFailure(GTA4L_EMMC_BLOCK_CONSUME_REASON_BUDGET);
		return;
	}

	firstBlock = GTA4L_EMMC_BLOCK_PARTREAD_BOOT_BASE_BYTES /
	    GTA4L_EMMC_BLOCK_CONSUME_SECTOR_BYTES;
	IOLockLock(reportLock);
	consumeActive = true;
	consumeInFlight = false;
	consumeActiveTag = GTA4L_EMMC_BLOCK_CONSUME_CASE_TAG;
	consumeActiveFirst = firstBlock;
	consumeActiveBlocks = GTA4L_EMMC_BLOCK_CONSUME_CASE_BLOCKS;
	consumeActiveEnd = firstBlock +
	    GTA4L_EMMC_BLOCK_CONSUME_CASE_BLOCKS;
	consumeObservedSubrequests = 0;
	consumeObservedBlocks = 0;
	consumeObservedMax = 0;
	consumeObservedOrder = 0;
	consumeObservedForeign = 0;
	IOLockUnlock(reportLock);

	(void)consumeClient->run(consumeBoot, 0,
	    GTA4L_EMMC_BLOCK_CONSUME_CASE_BYTES,
	    GTA4L_EMMC_BLOCK_CONSUME_CASE_TAG, &result);

	IOLockLock(reportLock);
	consumeActive = false;
	consumeInFlight = false;
	observedSubrequests = consumeObservedSubrequests;
	observedBlocks = consumeObservedBlocks;
	observedMax = consumeObservedMax;
	observedOrder = consumeObservedOrder;
	observedForeign = consumeObservedForeign;
	creditedC18 = consumeCreditedC18;
	creditedC18b = consumeCreditedC18b;
	creditedStops = consumeCreditedStops;
	IOLockUnlock(reportLock);

	attempted = result.attempted;
	caseStatus = result.status;
	caseActual = result.actual;
	reason = result.reason;
	if ((reason == GTA4L_EMMC_BLOCK_CONSUME_REASON_NONE) &&
	    (observedForeign != 0u)) {
		reason = GTA4L_EMMC_BLOCK_CONSUME_REASON_FOREIGN;
	}
	if ((reason == GTA4L_EMMC_BLOCK_CONSUME_REASON_NONE) &&
	    ((observedOrder != 0u) || (observedSubrequests != 1u))) {
		reason = GTA4L_EMMC_BLOCK_CONSUME_REASON_ORDER;
	}

	if (reportCancel) {
		consumeReportCancel();
		return;
	}

	if (consumeBootOpen && (consumeBoot != nullptr)) {
		consumeBoot->close(consumeClient, 0);
		consumeBootOpen = false;
		IOLockLock(reportLock);
		report.consume_close = 1;
		IOLockUnlock(reportLock);
	}
	if (consumeClient != nullptr) {
		consumeClient->release();
		consumeClient = nullptr;
	}
	releaseConsumeMedia();

	IOLockLock(reportLock);
	report.consume_reason = reason;
	report.consume_passed = (reason ==
	    GTA4L_EMMC_BLOCK_CONSUME_REASON_NONE) ? 1u : 0u;
	report.consume_failed = (reason ==
	    GTA4L_EMMC_BLOCK_CONSUME_REASON_NONE) ? 0u : 1u;
	report.consume_reads = attempted;
	report.consume_bytes = (attempted != 0u) ?
	    GTA4L_EMMC_BLOCK_CONSUME_CASE_BYTES : 0u;
	report.consume_span = (attempted != 0u) ?
	    GTA4L_EMMC_BLOCK_CONSUME_CASE_BYTES : 0u;
	report.consume_blocks = (attempted != 0u) ?
	    GTA4L_EMMC_BLOCK_CONSUME_CASE_BLOCKS : 0u;
	report.consume_subrequests = observedSubrequests;
	report.consume_max = observedMax;
	report.consume_foreign = observedForeign;
	report.consume_fails = ((result.reason ==
	    GTA4L_EMMC_BLOCK_CONSUME_REASON_READ) ||
	    (result.reason == GTA4L_EMMC_BLOCK_CONSUME_REASON_SHORT)) ?
	    1u : 0u;
	report.consume_mismatch = 0;
	if (result.reason == GTA4L_EMMC_BLOCK_CONSUME_REASON_ALLOC) {
		report.consume_alloc = 1;
	}
	report.consume_last_index = 0;
	report.consume_last_target =
	    GTA4L_EMMC_BLOCK_CONSUME_TARGET_BOOT;
	report.consume_last_start = 0;
	report.consume_last_length = GTA4L_EMMC_BLOCK_CONSUME_CASE_BYTES;
	report.consume_last_span = GTA4L_EMMC_BLOCK_CONSUME_CASE_BYTES;
	report.consume_last_status = caseStatus;
	report.consume_last_actual = caseActual;
	report.consume_last_subrequests = observedSubrequests;
	report.consume_last_blocks = observedBlocks;
	report.consume_last_max = observedMax;
	memcpy(report.consume_last_digest, result.digest,
	    sizeof(report.consume_last_digest));
	if (reason != GTA4L_EMMC_BLOCK_CONSUME_REASON_NONE) {
		report.consume_fail_index = 0;
		report.consume_fail_reason = reason;
		report.consume_fail_status = caseStatus;
		report.consume_fail_actual = caseActual;
		report.consume_fail_target =
		    GTA4L_EMMC_BLOCK_CONSUME_TARGET_BOOT;
		report.consume_fail_start = 0;
		report.consume_fail_length =
		    GTA4L_EMMC_BLOCK_CONSUME_CASE_BYTES;
		report.consume_fail_span =
		    GTA4L_EMMC_BLOCK_CONSUME_CASE_BYTES;
		report.consume_fail_requested = (attempted != 0u) ?
		    GTA4L_EMMC_BLOCK_CONSUME_CASE_BLOCKS : 0u;
		report.consume_fail_completed =
		    (caseActual > (uint64_t)GTA4L_EMMC_BLOCK_CONSUME_CASE_BYTES) ?
		    GTA4L_EMMC_BLOCK_CONSUME_CASE_BLOCKS :
		    (uint32_t)(caseActual /
		    GTA4L_EMMC_BLOCK_CONSUME_SECTOR_BYTES);
		memcpy(report.consume_fail_digest, result.digest,
		    sizeof(report.consume_fail_digest));
	}
	complete = ((report.consume_cases ==
	    GTA4L_EMMC_BLOCK_CONSUME_CASES) &&
	    (report.consume_passed == report.consume_cases) &&
	    (report.consume_failed == 0u) &&
	    (report.consume_reason ==
	    GTA4L_EMMC_BLOCK_CONSUME_REASON_NONE) &&
	    (report.consume_reads == 1u) &&
	    (report.consume_bytes ==
	    GTA4L_EMMC_BLOCK_CONSUME_CASE_BYTES) &&
	    (report.consume_span ==
	    GTA4L_EMMC_BLOCK_CONSUME_CASE_BYTES) &&
	    (report.consume_blocks ==
	    GTA4L_EMMC_BLOCK_CONSUME_CASE_BLOCKS) &&
	    (report.consume_subrequests == 1u) &&
	    (report.consume_max ==
	    GTA4L_EMMC_BLOCK_CONSUME_CASE_BLOCKS) &&
	    (report.consume_foreign == 0u) &&
	    (report.consume_fails == 0u) &&
	    (report.consume_cancel == 0u) &&
	    (report.consume_budget == 0u) &&
	    (report.consume_media == 0u) &&
	    (report.consume_part == 0u) &&
	    (report.consume_open == 1u) &&
	    (report.consume_close == 1u) &&
	    (report.consume_alloc == 0u) &&
	    (report.consume_client == 1u) &&
	    (report.consume_mismatch == 0u) &&
	    (report.consume_limit ==
	    GTA4L_EMMC_BLOCK_CONSUME_MAX_BLOCKS) &&
	    (report.consume_segments ==
	    GTA4L_EMMC_BLOCK_CONSUME_SEGMENTS) &&
	    (creditedC18 == 1u) &&
	    (creditedC18b ==
	    GTA4L_EMMC_BLOCK_CONSUME_CASE_BLOCKS) &&
	    (creditedStops == 1u)) ? 1u : 0u;
	report.consume_complete = complete;
	IOLockUnlock(reportLock);
	panicWithReport();
}

void
Gta4lEmmcBlock::releaseConsumeMedia()
{
	if (consumeBootOpen && (consumeBoot != nullptr)) {
		consumeBoot->close(consumeClient, 0);
		consumeBootOpen = false;
		IOLockLock(reportLock);
		report.consume_close = 1;
		IOLockUnlock(reportLock);
	}
	if (consumeClient != nullptr) {
		consumeClient->release();
		consumeClient = nullptr;
	}
	if (consumeBoot != nullptr) {
		consumeBoot->release();
		consumeBoot = nullptr;
	}
	if (consumeWholeOpen && (consumeWhole != nullptr)) {
		consumeWhole->close(this, 0);
		consumeWholeOpen = false;
	}
	if (consumeWhole != nullptr) {
		consumeWhole->release();
		consumeWhole = nullptr;
	}
}

void
Gta4lEmmcBlock::consumeReportFailure(uint32_t reason)
{
	IOLockLock(reportLock);
	report.consume_reason = reason;
	report.consume_failed = 1;
	report.consume_complete = 0;
	report.consume_fail_reason = reason;
	consumeActive = false;
	consumeInFlight = false;
	if (reason == GTA4L_EMMC_BLOCK_CONSUME_REASON_MEDIA) {
		report.consume_media = 1;
	}
	if (reason == GTA4L_EMMC_BLOCK_CONSUME_REASON_PART) {
		report.consume_part = 1;
	}
	if (reason == GTA4L_EMMC_BLOCK_CONSUME_REASON_ALLOC) {
		report.consume_alloc = 1;
	}
	if (reason == GTA4L_EMMC_BLOCK_CONSUME_REASON_BUDGET) {
		report.consume_budget = 1;
	}
	IOLockUnlock(reportLock);
	releaseConsumeMedia();
	panicWithReport();
}

void
Gta4lEmmcBlock::consumeReportCancel()
{
	IOLockLock(reportLock);
	report.consume_cancel = 1;
	report.consume_reason = GTA4L_EMMC_BLOCK_CONSUME_REASON_CANCEL;
	report.consume_complete = 0;
	consumeActive = false;
	consumeInFlight = false;
	IOLockUnlock(reportLock);
	releaseConsumeMedia();
	reportDone = true;
}

uint64_t
Gta4lEmmcBlock::consumeElapsedMs()
{
	uint64_t now = gta4l_emmc_platform_counter();
	uint64_t hz = gta4l_emmc_platform_counter_hz();
	uint64_t ticks_per_ms;

	if (hz == 0) {
		return 0;
	}
	ticks_per_ms = hz / 1000u;
	if (ticks_per_ms == 0) {
		ticks_per_ms = 1;
	}
	return (now - consumeReadStart) / ticks_per_ms;
}

bool
Gta4lEmmcBlock::consumeObserve(IOMemoryDescriptor *buffer, UInt64 block,
    UInt64 nblks)
{
	uint32_t tag;
	uint64_t end;

	if (!consumeMode || (buffer == nullptr)) {
		return false;
	}
	tag = (uint32_t)buffer->getTag();
	IOLockLock(reportLock);
	if (!consumeActive) {
		IOLockUnlock(reportLock);
		return false;
	}
	if ((tag == 0u) || (tag != consumeActiveTag) ||
	    (block != consumeActiveFirst) ||
	    (nblks != consumeActiveBlocks)) {
		if (consumeObservedForeign != 0xffffffffu) {
			consumeObservedForeign++;
		}
		IOLockUnlock(reportLock);
		return false;
	}
	end = (nblks > (~0ull - block)) ? ~0ull : (block + nblks);
	if (end > consumeActiveEnd) {
		if (consumeObservedForeign != 0xffffffffu) {
			consumeObservedForeign++;
		}
		IOLockUnlock(reportLock);
		return false;
	}
	if (consumeInFlight) {
		consumeObservedOrder = 1;
		IOLockUnlock(reportLock);
		return false;
	}
	consumeInFlight = true;
	if (consumeObservedSubrequests != 0xffffffffu) {
		consumeObservedSubrequests++;
	}
	if (nblks > 0xffffffffull) {
		consumeObservedBlocks = 0xffffffffu;
	} else if (consumeObservedBlocks <=
	    (0xffffffffu - (uint32_t)nblks)) {
		consumeObservedBlocks += (uint32_t)nblks;
	} else {
		consumeObservedBlocks = 0xffffffffu;
	}
	if (nblks > 0xffffffffull) {
		consumeObservedMax = 0xffffffffu;
	} else if ((uint32_t)nblks > consumeObservedMax) {
		consumeObservedMax = (uint32_t)nblks;
	}
	IOLockUnlock(reportLock);
	return true;
}

bool
Gta4lEmmcBlock::readWidthWindow(uint8_t *target, uint32_t *status,
    uint64_t *actual, uint32_t *subrequests, uint32_t *blocks,
    uint32_t *max, bool *stopOk)
{
	struct gta4l_emmc_block_counters before;
	struct gta4l_emmc_block_counters after;
	uint64_t completed = 0;
	uint32_t chunkDelta;
	uint32_t blockDelta;
	uint32_t stopDelta;
	uint32_t stopFailDelta;
	int32_t rawStatus;
	int result;

	if ((target == nullptr) || (status == nullptr) || (actual == nullptr) ||
	    (subrequests == nullptr) || (blocks == nullptr) ||
	    (max == nullptr) || (stopOk == nullptr)) {
		return false;
	}
	*status = 0;
	*actual = 0;
	*subrequests = 0;
	*blocks = 0;
	*max = 0;
	*stopOk = false;
	before = block.counters;
	widthCaptureBuffer = target;
	widthCaptureCopied = 0;
	widthCaptureLimit = GTA4L_EMMC_BLOCK_WIDTH_CASE_BYTES;
	widthCaptureActive = true;
	result = gta4l_emmc_block_read(&block,
	    GTA4L_EMMC_BLOCK_WIDTH_LBA,
	    GTA4L_EMMC_BLOCK_WIDTH_CASE_BLOCKS,
	    GTA4L_EMMC_BLOCK_WIDTH_CASE_BYTES,
	    GTA4L_EMMC_BLOCK_READ, &completed);
	widthCaptureActive = false;
	after = block.counters;
	chunkDelta = (after.cmd18_chunks >= before.cmd18_chunks) ?
	    (uint32_t)(after.cmd18_chunks - before.cmd18_chunks) : 0u;
	blockDelta = (after.blocks >= before.blocks) ?
	    (uint32_t)(after.blocks - before.blocks) : 0u;
	stopDelta = (after.stop_attempts >= before.stop_attempts) ?
	    (uint32_t)(after.stop_attempts - before.stop_attempts) : 0u;
	stopFailDelta = (after.stop_failures >= before.stop_failures) ?
	    (uint32_t)(after.stop_failures - before.stop_failures) : 0u;
	rawStatus = result;
	if ((result != GTA4L_EMMC_BLOCK_OK) &&
	    (block.counters.first_fail_valid != 0) &&
	    (block.counters.first_fail_block >= GTA4L_EMMC_BLOCK_WIDTH_LBA) &&
	    (block.counters.first_fail_block <
	    GTA4L_EMMC_BLOCK_WIDTH_LBA +
	    GTA4L_EMMC_BLOCK_WIDTH_CASE_BLOCKS)) {
		rawStatus = block.counters.first_fail_error;
	}
	*status = (uint32_t)rawStatus;
	*actual = completed;
	*subrequests = (after.requests >= before.requests) ?
	    (uint32_t)(after.requests - before.requests) : 0u;
	*blocks = blockDelta;
	/* The production core issues the two-block case as exactly one
	 * CMD18 chunk, so the largest observed subrequest is the chunk. */
	*max = (chunkDelta == 1u) ?
	    GTA4L_EMMC_BLOCK_WIDTH_CASE_BLOCKS : 0u;
	*stopOk = (result == GTA4L_EMMC_BLOCK_OK) && (chunkDelta == 1u) &&
	    (blockDelta == GTA4L_EMMC_BLOCK_WIDTH_CASE_BLOCKS) &&
	    (stopDelta == 1u) && (stopFailDelta == 0u) &&
	    (after.last_stop_result == 0);
	return (result == GTA4L_EMMC_BLOCK_OK) &&
	    (completed == GTA4L_EMMC_BLOCK_WIDTH_CASE_BYTES) &&
	    (*subrequests == 1u) &&
	    (*blocks == GTA4L_EMMC_BLOCK_WIDTH_CASE_BLOCKS) &&
	    (*max == GTA4L_EMMC_BLOCK_WIDTH_CASE_BLOCKS) && *stopOk;
}

void
Gta4lEmmcBlock::widthRecordSwitch(
    const struct gta4l_emmc_bus_result *bus)
{
	if (bus == nullptr) {
		return;
	}
	IOLockLock(reportLock);
	report.width_switch = bus->requested;
	report.width_verified = bus->verified;
	report.width_hb = bus->host_before;
	report.width_ha = bus->host_after;
	report.width_rb = bus->switched;
	report.width_cmd6 = bus->cmd6_attempts;
	IOLockUnlock(reportLock);
}

void
Gta4lEmmcBlock::widthRecordRevert(
    const struct gta4l_emmc_bus_result *bus)
{
	if (bus == nullptr) {
		return;
	}
	IOLockLock(reportLock);
	report.width_revert = bus->requested;
	report.width_rverified = bus->verified;
	report.width_rhb = bus->host_before;
	report.width_rha = bus->host_after;
	report.width_rcmd6 = bus->cmd6_attempts;
	IOLockUnlock(reportLock);
}

void
Gta4lEmmcBlock::widthLatchFailure(uint32_t stage, int32_t status,
    uint64_t actual, const uint8_t *digest)
{
	IOLockLock(reportLock);
	if (widthFailStage == GTA4L_EMMC_BLOCK_WIDTH_REASON_NONE) {
		widthFailStage = stage;
		widthFailStatus = status;
		widthFailActual = actual;
		if (digest != nullptr) {
			memcpy(widthFailDigest, digest,
			    sizeof(widthFailDigest));
		} else {
			bzero(widthFailDigest, sizeof(widthFailDigest));
		}
	}
	report.width_passed = 0;
	report.width_failed = 1;
	report.width_reason = widthFailStage;
	report.width_fail_stage = widthFailStage;
	report.width_fail_status = widthFailStatus;
	report.width_fail_actual = widthFailActual;
	memcpy(report.width_fail_digest, widthFailDigest,
	    sizeof(report.width_fail_digest));
	report.width = 1;
	report.width_cases = GTA4L_EMMC_BLOCK_WIDTH_CASES;
	report.width_limit = GTA4L_EMMC_BLOCK_MAX_BLOCKS;
	report.width_segments = 1u;
	report.width_capacity = capacityBlocks;
	report.width_complete = 0;
	IOLockUnlock(reportLock);
}

void
Gta4lEmmcBlock::widthReportCancel()
{
	widthLatchFailure(GTA4L_EMMC_BLOCK_WIDTH_REASON_CANCEL, 0, 0,
	    nullptr);
	IOLockLock(reportLock);
	report.width_cancel = 1;
	report.width_reason = GTA4L_EMMC_BLOCK_WIDTH_REASON_CANCEL;
	report.width_complete = 0;
	IOLockUnlock(reportLock);
	reportDone = true;
}

bool
Gta4lEmmcBlock::widthAttemptRevert()
{
	int result;

	bzero(&widthRevert, sizeof(widthRevert));
	result = gta4l_emmc_set_bus_width_recover(&host, 1u,
	    widthBaseline, &widthRevert);
	widthRevertStatus = result;
	widthRecordRevert(&widthRevert);
	return (result == GTA4L_EMMC_OK) &&
	    (widthRevert.verified == 1u) &&
	    (host.bus_width == GTA4L_EMMC_EXT_CSD_BUS_WIDTH_1) &&
	    ((widthRevert.host_after &
	    (GTA4L_EMMC_HOST_CONTROL_4BIT |
	    GTA4L_EMMC_HOST_CONTROL_8BIT)) == 0u);
}

bool
Gta4lEmmcBlock::acquireWidthGate(uint32_t timeoutMs)
{
	uint64_t start;
	uint64_t hz;
	uint64_t deadline;

	if (gate == nullptr) {
		return false;
	}
	hz = gta4l_emmc_platform_counter_hz();
	if (hz == 0u) {
		return false;
	}
	start = gta4l_emmc_platform_counter();
	deadline = ((uint64_t)timeoutMs * hz) / 1000u;
	while (!IOLockTryLock(gate)) {
		if ((gta4l_emmc_platform_counter() - start) >= deadline) {
			return false;
		}
		IOSleep(GTA4L_EMMC_BLOCK_WIDTH_GATE_STEP_MS);
	}
	return true;
}

void
Gta4lEmmcBlock::runWidth()
{
	uint32_t status = 0;
	uint64_t actual = 0;
	uint32_t subrequests = 0;
	uint32_t blocks = 0;
	uint32_t max = 0;
	bool stopOk = false;
	bool readOk;
	bool revertOk;
	uint32_t reason = GTA4L_EMMC_BLOCK_WIDTH_REASON_NONE;
	uint32_t complete;
	uint32_t match = 0;
	uint64_t startTicks;
	uint64_t elapsedMs = 0;
	uint64_t hz;
	uint64_t ticksPerMs;

	IOLockLock(reportLock);
	report.width = 1;
	report.width_cases = GTA4L_EMMC_BLOCK_WIDTH_CASES;
	report.width_complete = 0;
	report.width_reason = GTA4L_EMMC_BLOCK_WIDTH_REASON_NONE;
	report.width_switch = widthSwitch.requested;
	report.width_verified = widthSwitch.verified;
	report.width_hb = widthSwitch.host_before;
	report.width_ha = widthSwitch.host_after;
	report.width_rb = widthSwitch.switched;
	report.width_cmd6 = widthSwitch.cmd6_attempts;
	report.width_limit = GTA4L_EMMC_BLOCK_MAX_BLOCKS;
	report.width_segments = 1u;
	report.width_capacity = capacityBlocks;
	IOLockUnlock(reportLock);

	if (reportCancel) {
		widthReportCancel();
		return;
	}

	startTicks = gta4l_emmc_platform_counter();
	bzero(widthObserved, GTA4L_EMMC_BLOCK_WIDTH_CASE_BYTES);
	if (!acquireWidthGate(GTA4L_EMMC_BLOCK_WIDTH_GATE_MS)) {
		hz = gta4l_emmc_platform_counter_hz();
		ticksPerMs = hz / 1000u;
		if (ticksPerMs != 0) {
			elapsedMs =
			    (gta4l_emmc_platform_counter() - startTicks) /
			    ticksPerMs;
		}
		/* The in-flight request still owns the gate. Leave the card
		 * at the switched width, take media offline and report a
		 * terminal gate failure without claiming a revert. */
		online = false;
		widthLatchFailure(GTA4L_EMMC_BLOCK_WIDTH_REASON_GATE,
		    0, 0, nullptr);
		IOLockLock(reportLock);
		report.width_budget = (elapsedMs >=
		    GTA4L_EMMC_BLOCK_WIDTH_REPORT_MS) ? 1u : 0u;
		IOLockUnlock(reportLock);
		panicWithReportNoGate();
		return;
	}
	readOk = readWidthWindow(widthObserved, &status, &actual,
	    &subrequests, &blocks, &max, &stopOk);
	if (actual != 0) {
		gta4l_emmc_block_sha256(widthObserved,
		    GTA4L_EMMC_BLOCK_WIDTH_CASE_BYTES,
		    widthObservedDigest);
	} else {
		bzero(widthObservedDigest, sizeof(widthObservedDigest));
	}
	if (readOk && (memcmp(widthReference, widthObserved,
	    GTA4L_EMMC_BLOCK_WIDTH_CASE_BYTES) == 0)) {
		match = 1;
	}
	if (!readOk) {
		reason = GTA4L_EMMC_BLOCK_WIDTH_REASON_READ;
	} else if (match == 0u) {
		reason = GTA4L_EMMC_BLOCK_WIDTH_REASON_MATCH;
	}
	/* The revert runs under the same gate as the 4-bit read, including
	 * after a failed or mismatched read. */
	revertOk = widthAttemptRevert();
	if (!revertOk && (reason == GTA4L_EMMC_BLOCK_WIDTH_REASON_NONE)) {
		reason = GTA4L_EMMC_BLOCK_WIDTH_REASON_REVERT;
	}
	/* Any failed 4-bit read, comparison or revert takes the media
	 * offline before the terminal report, matching the read callback
	 * failure contract. The success path stays online for publication. */
	if (reason != GTA4L_EMMC_BLOCK_WIDTH_REASON_NONE) {
		online = false;
	}
	IOLockUnlock(gate);
#ifdef GTA4L_EMMC_BLOCK_HOST_TEST
	if (gta4l_test_width_hook != nullptr) {
		gta4l_test_width_hook(GTA4L_TEST_WIDTH_PHASE_AFTER_READ);
	}
#endif
	hz = gta4l_emmc_platform_counter_hz();
	ticksPerMs = hz / 1000u;
	if (ticksPerMs != 0) {
		elapsedMs = (gta4l_emmc_platform_counter() - startTicks) /
		    ticksPerMs;
	}

	IOLockLock(reportLock);
	report.width_reads = 2;
	report.width_bytes = (uint32_t)(widthRefActual + actual);
	report.width_blocks = widthRefBlocks + blocks;
	report.width_subrequests = widthRefSubrequests + subrequests;
	report.width_max = (max > widthRefMax) ? max : widthRefMax;
	report.width_match = match;
	report.width_mismatch = (readOk && (match == 0u)) ? 1u : 0u;
	report.width_fails = (readOk) ? 0u : 1u;
	report.width_budget = (elapsedMs >=
	    GTA4L_EMMC_BLOCK_WIDTH_REPORT_MS) ? 1u : 0u;
	report.width_last_index = 0;
	report.width_last_lba = GTA4L_EMMC_BLOCK_WIDTH_LBA;
	report.width_last_start = 0;
	report.width_last_length = GTA4L_EMMC_BLOCK_WIDTH_CASE_BYTES;
	report.width_last_span = GTA4L_EMMC_BLOCK_WIDTH_CASE_BYTES;
	report.width_last_actual = actual;
	report.width_last_status = (int32_t)status;
	report.width_last_subrequests = subrequests;
	report.width_last_blocks = blocks;
	report.width_last_max = max;
	memcpy(report.width_last_digest, widthObservedDigest,
	    sizeof(report.width_last_digest));
	memcpy(report.width_last_predigest, widthReferenceDigest,
	    sizeof(report.width_last_predigest));
	report.width_last_match = match;
	IOLockUnlock(reportLock);

	if (reportCancel) {
		widthReportCancel();
		return;
	}
	if (reason == GTA4L_EMMC_BLOCK_WIDTH_REASON_REVERT) {
		widthLatchFailure(reason, widthRevertStatus, 0, nullptr);
	} else if (reason != GTA4L_EMMC_BLOCK_WIDTH_REASON_NONE) {
		widthLatchFailure(reason, (int32_t)status, actual,
		    (actual != 0) ? widthObservedDigest : nullptr);
	}

#ifdef GTA4L_EMMC_BLOCK_HOST_TEST
	/* Interleaving seam: the first-failure latch is already preserved, but
	 * the success/failure commit and complete computation have not run. */
	if (gta4l_test_width_hook != nullptr) {
		gta4l_test_width_hook(GTA4L_TEST_WIDTH_PHASE_BEFORE_TERMINAL);
	}
#endif

	IOLockLock(reportLock);
	if (reason == GTA4L_EMMC_BLOCK_WIDTH_REASON_NONE) {
		report.width_passed = GTA4L_EMMC_BLOCK_WIDTH_CASES;
		report.width_failed = 0;
		report.width_reason = GTA4L_EMMC_BLOCK_WIDTH_REASON_NONE;
	} else {
		report.width_passed = 0;
		report.width_failed = 1;
		report.width_reason = reason;
	}
	complete = ((report.width_cases ==
	    GTA4L_EMMC_BLOCK_WIDTH_CASES) &&
	    (report.width_passed == GTA4L_EMMC_BLOCK_WIDTH_CASES) &&
	    (report.width_failed == 0u) &&
	    (report.width_reason == GTA4L_EMMC_BLOCK_WIDTH_REASON_NONE) &&
	    (report.width_switch == GTA4L_EMMC_BLOCK_WIDTH_BITS_4) &&
	    (report.width_verified == 1u) &&
	    ((report.width_hb & GTA4L_EMMC_HOST_CONTROL_4BIT) == 0u) &&
	    ((report.width_ha & GTA4L_EMMC_HOST_CONTROL_4BIT) ==
	    GTA4L_EMMC_HOST_CONTROL_4BIT) &&
	    (report.width_cmd6 == 1u) &&
	    (report.width_reads == 2u) &&
	    (report.width_bytes ==
	    (uint32_t)(GTA4L_EMMC_BLOCK_WIDTH_CASE_BYTES * 2u)) &&
	    (report.width_blocks ==
	    (uint32_t)(GTA4L_EMMC_BLOCK_WIDTH_CASE_BLOCKS * 2u)) &&
	    (report.width_subrequests == 2u) &&
	    (report.width_max == GTA4L_EMMC_BLOCK_WIDTH_CASE_BLOCKS) &&
	    (report.width_match == 1u) &&
	    (report.width_mismatch == 0u) &&
	    (report.width_fails == 0u) &&
	    (report.width_cancel == 0u) &&
	    (report.width_budget == 0u) &&
	    (report.width_revert == 1u) &&
	    (report.width_rverified == 1u) &&
	    ((report.width_rhb & GTA4L_EMMC_HOST_CONTROL_4BIT) ==
	    GTA4L_EMMC_HOST_CONTROL_4BIT) &&
	    ((report.width_rha &
	    (GTA4L_EMMC_HOST_CONTROL_4BIT |
	    GTA4L_EMMC_HOST_CONTROL_8BIT)) == 0u) &&
	    (report.width_rcmd6 >= 1u) && (report.width_rcmd6 <= 2u) &&
	    (report.width_limit == GTA4L_EMMC_BLOCK_MAX_BLOCKS) &&
	    (report.width_segments == 1u) &&
	    (report.width_capacity == capacityBlocks) &&
	    (widthRefStatus == 0u) &&
	    (widthRefActual == GTA4L_EMMC_BLOCK_WIDTH_CASE_BYTES) &&
	    (widthRefSubrequests == 1u) &&
	    (widthRefBlocks == GTA4L_EMMC_BLOCK_WIDTH_CASE_BLOCKS) &&
	    (widthRefMax == GTA4L_EMMC_BLOCK_WIDTH_CASE_BLOCKS) &&
	    (widthRefStopOk) && stopOk) ? 1u : 0u;
	report.width_complete = complete;
	IOLockUnlock(reportLock);
	panicWithReport();
}

uint64_t
Gta4lEmmcBlock::widthholdElapsedMs()
{
	uint64_t now = gta4l_emmc_platform_counter();
	uint64_t hz = gta4l_emmc_platform_counter_hz();
	uint64_t ticks_per_ms;

	if (hz == 0) {
		return 0;
	}
	ticks_per_ms = hz / 1000u;
	if (ticks_per_ms == 0) {
		ticks_per_ms = 1;
	}
	return (now - widthholdReadStart) / ticks_per_ms;
}

uint32_t
Gta4lEmmcBlock::widthholdCaseCount() const
{
	/* widthpub repeats the four fixed two-block offsets for a second
	 * pass under the one shared case-loop budget. */
	return widthpubMode ? GTA4L_EMMC_BLOCK_WIDTHPUB_CASES :
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASES;
}

bool
Gta4lEmmcBlock::widthholdObserve(IOMemoryDescriptor *buffer, UInt64 block,
    UInt64 nblks)
{
	uint32_t tag;
	uint64_t end;

	if ((!widthholdMode && !widthpubMode && !speedMode &&
	    !bulkMode) ||
	    (buffer == nullptr)) {
		return false;
	}
	tag = (uint32_t)buffer->getTag();
	IOLockLock(reportLock);
	if (!widthholdActive) {
		IOLockUnlock(reportLock);
		return false;
	}
	if ((tag == 0u) || (tag != widthholdActiveTag) ||
	    (block != widthholdActiveFirst) ||
	    (nblks != widthholdActiveBlocks)) {
		if (widthholdObservedForeign != 0xffffffffu) {
			widthholdObservedForeign++;
		}
		IOLockUnlock(reportLock);
		return false;
	}
	end = (nblks > (~0ull - block)) ? ~0ull : (block + nblks);
	if (end > widthholdActiveEnd) {
		if (widthholdObservedForeign != 0xffffffffu) {
			widthholdObservedForeign++;
		}
		IOLockUnlock(reportLock);
		return false;
	}
	if (widthholdInFlight) {
		widthholdObservedOrder = 1;
		IOLockUnlock(reportLock);
		return false;
	}
	widthholdInFlight = true;
	if (widthholdObservedSubrequests != 0xffffffffu) {
		widthholdObservedSubrequests++;
	}
	if (nblks > 0xffffffffull) {
		widthholdObservedBlocks = 0xffffffffu;
	} else if (widthholdObservedBlocks <=
	    (0xffffffffu - (uint32_t)nblks)) {
		widthholdObservedBlocks += (uint32_t)nblks;
	} else {
		widthholdObservedBlocks = 0xffffffffu;
	}
	if (nblks > 0xffffffffull) {
		widthholdObservedMax = 0xffffffffu;
	} else if ((uint32_t)nblks > widthholdObservedMax) {
		widthholdObservedMax = (uint32_t)nblks;
	}
	IOLockUnlock(reportLock);
	return true;
}

bool
Gta4lEmmcBlock::readWidthholdReference()
{
	struct gta4l_emmc_block_counters before;
	struct gta4l_emmc_block_counters after;
	uint64_t completed = 0;
	uint32_t chunkDelta;
	uint32_t blockDelta;
	uint32_t stopDelta;
	uint32_t stopFailDelta;
	int32_t rawStatus;
	int result;

	widthholdRefStatus = 0;
	widthholdRefActual = 0;
	widthholdRefSubrequests = 0;
	widthholdRefBlocks = 0;
	widthholdRefMax = 0;
	widthholdRefChunks = 0;
	widthholdRefStops = 0;
	widthholdRefStopFail = 0;
	widthholdRefStopOk = false;
	before = block.counters;
	widthCaptureBuffer = widthholdReference;
	widthCaptureCopied = 0;
	widthCaptureLimit = GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BYTES;
	widthCaptureActive = true;
	result = gta4l_emmc_block_read(&block,
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_LBA,
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BLOCKS,
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BYTES,
	    GTA4L_EMMC_BLOCK_READ, &completed);
	widthCaptureActive = false;
	after = block.counters;
	chunkDelta = (after.cmd18_chunks >= before.cmd18_chunks) ?
	    (uint32_t)(after.cmd18_chunks - before.cmd18_chunks) : 0u;
	blockDelta = (after.blocks >= before.blocks) ?
	    (uint32_t)(after.blocks - before.blocks) : 0u;
	stopDelta = (after.stop_attempts >= before.stop_attempts) ?
	    (uint32_t)(after.stop_attempts - before.stop_attempts) : 0u;
	stopFailDelta = (after.stop_failures >= before.stop_failures) ?
	    (uint32_t)(after.stop_failures - before.stop_failures) : 0u;
	rawStatus = result;
	if ((result != GTA4L_EMMC_BLOCK_OK) &&
	    (block.counters.first_fail_valid != 0) &&
	    (block.counters.first_fail_block >=
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_LBA) &&
	    (block.counters.first_fail_block <
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_LBA +
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BLOCKS)) {
		rawStatus = block.counters.first_fail_error;
	}
	widthholdRefStatus = (uint32_t)rawStatus;
	widthholdRefActual = completed;
	widthholdRefSubrequests = (after.requests >= before.requests) ?
	    (uint32_t)(after.requests - before.requests) : 0u;
	widthholdRefBlocks = blockDelta;
	widthholdRefChunks = chunkDelta;
	widthholdRefStops = stopDelta;
	widthholdRefStopFail = stopFailDelta;
	widthholdRefMax = (chunkDelta != 0u) ?
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BLOCKS : 0u;
	widthholdRefStopOk = (result == GTA4L_EMMC_BLOCK_OK) &&
	    (completed == GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BYTES) &&
	    (chunkDelta == 1u) &&
	    (blockDelta == GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BLOCKS) &&
	    (stopDelta == 1u) &&
	    (stopFailDelta == 0u) && (after.last_stop_result == 0);
	return (result == GTA4L_EMMC_BLOCK_OK) &&
	    (completed == GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BYTES) &&
	    (widthholdRefSubrequests == 1u) &&
	    (blockDelta == GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BLOCKS) &&
	    (chunkDelta == 1u) &&
	    (stopDelta == 1u) &&
	    (stopFailDelta == 0u) && (after.last_stop_result == 0);
}

uint32_t
Gta4lEmmcBlock::widthholdDiscoverMedia()
{
	uint32_t wholeCount;
	uint32_t partCount;
	uint32_t waited;
	uint64_t wholeSize;
	uint64_t bootBase = 0;
	uint64_t bootSize = 0;
	uint32_t writable;
	OSBoolean *writableProperty;
	OSNumber *numberProperty;
	OSString *contentProperty;
	int check;

	widthholdWhole = nullptr;
	widthholdBoot = nullptr;
	wholeSize = (uint64_t)capacityBlocks * GTA4L_EMMC_BLOCK_BYTES;
	waited = 0;
	while (waited < GTA4L_EMMC_BLOCK_WIDTHHOLD_MEDIA_WAIT_MS) {
		if (reportCancel) {
			return GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_CANCEL;
		}
		wholeCount = 0;
		widthholdWhole = findExactWholeMedia(&wholeCount);
		if (wholeCount > 1u) {
			return GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_MEDIA;
		}
		if ((widthholdWhole != nullptr) && (wholeCount == 1u)) {
			break;
		}
		if (widthholdWhole != nullptr) {
			widthholdWhole->release();
			widthholdWhole = nullptr;
		}
		IOSleep(GTA4L_EMMC_BLOCK_WIDTHHOLD_STEP_MS);
		waited += GTA4L_EMMC_BLOCK_WIDTHHOLD_STEP_MS;
	}
	if (widthholdWhole == nullptr) {
		return GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_MEDIA;
	}
	writableProperty = OSDynamicCast(OSBoolean,
	    widthholdWhole->getProperty(kIOMediaWritableKey));
	if (writableProperty == nullptr) {
		/* A missing writable property is not implicit read-only. */
		return GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_MEDIA;
	}
	writable = writableProperty->getValue() ? 1u : 0u;
	contentProperty = OSDynamicCast(OSString,
	    widthholdWhole->getProperty(kIOMediaContentKey));
	copyContent(mediaContent, (contentProperty != nullptr) ?
	    contentProperty->getCStringNoCopy() : nullptr);
	IOLockLock(reportLock);
	report.media_valid = 1;
	report.whole = 1;
	report.base = 0;
	report.size = wholeSize;
	report.writable = writable;
	report.content = mediaContent;
	IOLockUnlock(reportLock);
	check = gta4l_emmc_block_media_check(0, wholeSize, capacityBlocks, 1,
	    (int)writable);
	if (check != 0) {
		return GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_MEDIA;
	}

	waited = 0;
	while (waited < GTA4L_EMMC_BLOCK_WIDTHHOLD_DEADLINE_MS) {
		if (reportCancel) {
			return GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_CANCEL;
		}
		partCount = 0;
		widthholdBoot = findPartitionMedia(
		    GTA4L_EMMC_BLOCK_PARTREAD_BOOT_BASE_BYTES,
		    GTA4L_EMMC_BLOCK_PARTREAD_BOOT_SIZE_BYTES,
		    &partCount);
		if (partCount > 1u) {
			widthholdLatchPartDiag(
			    GTA4L_EMMC_BLOCK_WIDTHHOLD_PART_DUPLICATE);
			return GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_PART;
		}
		if ((widthholdBoot != nullptr) && (partCount == 1u)) {
			break;
		}
		if (widthholdBoot != nullptr) {
			widthholdBoot->release();
			widthholdBoot = nullptr;
		}
		IOSleep(GTA4L_EMMC_BLOCK_WIDTHHOLD_STEP_MS);
		waited += GTA4L_EMMC_BLOCK_WIDTHHOLD_STEP_MS;
	}
	if (widthholdBoot == nullptr) {
		widthholdLatchPartDiag(
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_PART_NOTFOUND);
		return GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_PART;
	}
	numberProperty = OSDynamicCast(OSNumber,
	    widthholdBoot->getProperty(kIOMediaSizeKey));
	if (numberProperty == nullptr) {
		widthholdLatchPartDiag(
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_PART_SIZE);
		return GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_PART;
	}
	bootSize = numberProperty->unsigned64BitValue();
	if (bootSize != GTA4L_EMMC_BLOCK_PARTREAD_BOOT_SIZE_BYTES) {
		widthholdLatchPartDiag(
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_PART_SIZE);
		return GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_PART;
	}
	numberProperty = OSDynamicCast(OSNumber,
	    widthholdBoot->getProperty(kIOMediaBaseKey));
	if (numberProperty == nullptr) {
		widthholdLatchPartDiag(
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_PART_BASE);
		return GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_PART;
	}
	bootBase = numberProperty->unsigned64BitValue();
	if (bootBase != GTA4L_EMMC_BLOCK_PARTREAD_BOOT_BASE_BYTES) {
		widthholdLatchPartDiag(
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_PART_BASE);
		return GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_PART;
	}
	writableProperty = OSDynamicCast(OSBoolean,
	    widthholdBoot->getProperty(kIOMediaWritableKey));
	if ((writableProperty == nullptr) ||
	    writableProperty->getValue()) {
		widthholdLatchPartDiag(
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_PART_WRITABLE);
		return GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_PART;
	}
	/*
	 * Structural Content qualification only: the property must be present
	 * as an OSString. Its value is deliberately not compared. The stock
	 * partition scheme publishes a type-GUID string, and an attached
	 * storage client can replace Content with its Content Mask, so a
	 * friendly-name equality would reject valid media. Actual bytes stay
	 * protected by the same-boot reference comparison and the final-image
	 * host binding.
	 */
	contentProperty = OSDynamicCast(OSString,
	    widthholdBoot->getProperty(kIOMediaContentKey));
	if (contentProperty == nullptr) {
		widthholdLatchPartDiag(
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_PART_CONTENT);
		return GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_PART;
	}
	IOLockLock(reportLock);
	report.widthhold_partbase = (uint32_t)bootBase;
	report.widthhold_partsize = (uint32_t)bootSize;
	report.widthhold_partro = 1u;
	IOLockUnlock(reportLock);
	return GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE;
}

uint32_t
Gta4lEmmcBlock::widthholdReadCase(IOMedia *boot, uint32_t index,
    uint8_t *slice, uint32_t *status, uint64_t *actual,
    uint32_t *subrequests, uint32_t *blocks, uint32_t *max,
    bool *shapeOk)
{
	struct gta4l_emmc_widthhold_result result;
	uint64_t firstBlock;
	uint64_t start;
	uint32_t tag;
	uint32_t windowIndex;
	uint32_t observedSubrequests;
	uint32_t observedBlocks;
	uint32_t observedMax;
	uint32_t observedOrder;
	uint32_t observedForeign;
	bool ran;

	if ((boot == nullptr) || (slice == nullptr) || (status == nullptr) ||
	    (actual == nullptr) || (subrequests == nullptr) ||
	    (blocks == nullptr) || (max == nullptr) || (shapeOk == nullptr)) {
		return GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_ARG;
	}
	*status = 0;
	*actual = 0;
	*subrequests = 0;
	*blocks = 0;
	*max = 0;
	*shapeOk = false;
	windowIndex = widthpubMode ?
	    (index % GTA4L_EMMC_BLOCK_WIDTHPUB_CASE_OFFSETS) :
	    ((speedMode || bulkMode) ?
	    (index % GTA4L_EMMC_BLOCK_SPEED_CASE_OFFSETS) : index);
	start = (uint64_t)windowIndex *
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BYTES;
	firstBlock = GTA4L_EMMC_BLOCK_WIDTHHOLD_LBA +
	    ((uint64_t)windowIndex *
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BLOCKS);
	tag = ((speedMode || bulkMode) ?
	    GTA4L_EMMC_BLOCK_SPEED_TAG :
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_TAG) + index;
	bzero(slice, GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BYTES);
	bzero(&result, sizeof(result));
	IOLockLock(reportLock);
	widthholdActive = true;
	widthholdInFlight = false;
	widthholdActiveTag = tag;
	widthholdActiveFirst = firstBlock;
	widthholdActiveEnd = firstBlock +
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BLOCKS;
	widthholdActiveBlocks = GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BLOCKS;
	widthholdObservedSubrequests = 0;
	widthholdObservedBlocks = 0;
	widthholdObservedMax = 0;
	widthholdObservedOrder = 0;
	widthholdObservedForeign = 0;
	IOLockUnlock(reportLock);
	ran = widthholdClient->run(boot, start,
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BYTES, tag, slice, &result);
	IOLockLock(reportLock);
	widthholdActive = false;
	widthholdInFlight = false;
	observedSubrequests = widthholdObservedSubrequests;
	observedBlocks = widthholdObservedBlocks;
	observedMax = widthholdObservedMax;
	observedOrder = widthholdObservedOrder;
	observedForeign = widthholdObservedForeign;
	IOLockUnlock(reportLock);
	*status = (uint32_t)result.status;
	*actual = result.actual;
	*subrequests = observedSubrequests;
	*blocks = observedBlocks;
	*max = observedMax;
	*shapeOk = ran &&
	    (result.reason == GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE) &&
	    (observedForeign == 0u) && (observedOrder == 0u) &&
	    (observedSubrequests == 1u) &&
	    (observedBlocks == GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BLOCKS) &&
	    (observedMax == GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BLOCKS);
	if (!ran) {
		return (result.reason !=
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE) ?
		    result.reason : GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_DESC;
	}
	if (result.reason != GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE) {
		return result.reason;
	}
	if (observedForeign != 0u) {
		return GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_FOREIGN;
	}
	if (!*shapeOk) {
		return GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_ORDER;
	}
	if (!speedMode && !bulkMode &&
	    (memcmp(slice, widthholdReference + start,
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BYTES) != 0)) {
		return GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_MATCH;
	}
	return GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE;
}

void
Gta4lEmmcBlock::widthholdRecordSwitch(
    const struct gta4l_emmc_bus_result *bus)
{
	if (bus == nullptr) {
		return;
	}
	IOLockLock(reportLock);
	report.widthhold_switch = bus->requested;
	report.widthhold_verified = bus->verified;
	report.widthhold_hb = bus->host_before;
	report.widthhold_ha = bus->host_after;
	report.widthhold_rb = bus->switched;
	report.widthhold_cmd6 = bus->cmd6_attempts;
	IOLockUnlock(reportLock);
}

void
Gta4lEmmcBlock::widthholdRecordRevert(
    const struct gta4l_emmc_bus_result *bus)
{
	if (bus == nullptr) {
		return;
	}
	IOLockLock(reportLock);
	report.widthhold_revert = bus->requested;
	report.widthhold_rverified = bus->verified;
	report.widthhold_rhb = bus->host_before;
	report.widthhold_rha = bus->host_after;
	report.widthhold_rcmd6 = bus->cmd6_attempts;
	report.widthhold_rstatus = widthholdRevertStatus;
	IOLockUnlock(reportLock);
}

void
Gta4lEmmcBlock::widthholdLatchFailure(uint32_t stage, int32_t status,
    uint64_t actual, const uint8_t *digest)
{
	IOLockLock(reportLock);
	if (widthholdFailStage == GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE) {
		widthholdFailStage = stage;
		widthholdFailStatus = status;
		widthholdFailActual = (actual > 0xffffffffu) ?
		    0xffffffffu : (uint32_t)actual;
		widthholdFailIndex = widthholdCaseIndex;
		widthholdFailStart = widthholdCaseStart;
		widthholdFailLength = widthholdCaseLength;
		widthholdFailSpan = widthholdCaseSpan;
		widthholdFailBlocks = widthholdCaseBlocks;
		widthholdFailMax = widthholdCaseMax;
		if (digest != nullptr) {
			memcpy(widthholdFailDigest, digest,
			    sizeof(widthholdFailDigest));
		} else {
			bzero(widthholdFailDigest,
			    sizeof(widthholdFailDigest));
		}
	}
	report.widthhold = 1u;
	report.widthpub = widthpubMode ? 1u : 0u;
	report.widthhold_cases = widthholdCaseCount();
	report.widthhold_failed = 1u;
	report.widthhold_reason = widthholdFailStage;
	report.widthhold_complete = 0u;
	report.widthhold_refs = 1u;
	report.widthhold_refbytes =
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BYTES;
	report.widthhold_refblocks =
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BLOCKS;
	report.widthhold_refstatus = (int32_t)widthholdRefStatus;
	report.widthhold_refchunks = widthholdRefChunks;
	report.widthhold_refstops = widthholdRefStops;
	report.widthhold_refstopfail = widthholdRefStopFail;
	report.widthhold_limit = GTA4L_EMMC_BLOCK_MAX_BLOCKS;
	report.widthhold_segments = 1u;
	report.widthhold_capacity = capacityBlocks;
	report.widthhold_fail_index = widthholdFailIndex;
	report.widthhold_fail_status = widthholdFailStatus;
	report.widthhold_fail_actual = widthholdFailActual;
	report.widthhold_fail_start = widthholdFailStart;
	report.widthhold_fail_length = widthholdFailLength;
	report.widthhold_fail_span = widthholdFailSpan;
	report.widthhold_fail_blocks = widthholdFailBlocks;
	report.widthhold_fail_max = widthholdFailMax;
	memcpy(report.widthhold_fail_digest, widthholdFailDigest,
	    sizeof(report.widthhold_fail_digest));
	IOLockUnlock(reportLock);
}

void
Gta4lEmmcBlock::widthholdLatchPartDiag(uint32_t diag)
{
	IOLockLock(reportLock);
	if (report.widthhold_partdiag == 0u) {
		report.widthhold_partdiag = diag;
	}
	IOLockUnlock(reportLock);
}

void
Gta4lEmmcBlock::widthholdFatal(uint32_t reason, int32_t status)
{
	widthholdLatchFailure(reason, status, 0, nullptr);
	online = false;
	(void)widthholdSynchronousRecover();
	if (widthholdGateTimedOut) {
		panicWithReportNoGate();
	} else {
		panicWithReport();
	}
}

void
Gta4lEmmcBlock::widthholdReportCancel()
{
	IOLockLock(reportLock);
	report.widthhold_cancel = 1u;
	report.widthhold_complete = 0u;
	IOLockUnlock(reportLock);
	widthholdLatchFailure(
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_CANCEL, 0, 0, nullptr);
}

bool
Gta4lEmmcBlock::widthholdAttemptRevert()
{
	int result;

	bzero(&widthholdRevert, sizeof(widthholdRevert));
	widthholdRevertStatus = 0;
	result = gta4l_emmc_set_bus_width_recover(&host, 1u,
	    widthBaseline, &widthholdRevert);
	widthholdRevertStatus = result;
	widthholdRecordRevert(&widthholdRevert);
	return (result == GTA4L_EMMC_OK) &&
	    (widthholdRevert.verified == 1u) &&
	    (host.bus_width == GTA4L_EMMC_EXT_CSD_BUS_WIDTH_1) &&
	    ((widthholdRevert.host_after &
	    (GTA4L_EMMC_HOST_CONTROL_4BIT |
	    GTA4L_EMMC_HOST_CONTROL_8BIT)) == 0u) &&
	    (widthholdRevert.cmd6_attempts >= 1u) &&
	    (widthholdRevert.cmd6_attempts <= 2u);
}

bool
Gta4lEmmcBlock::widthholdSynchronousRecover()
{
	bool revertOk;

	widthholdGateTimedOut = false;
	if (!acquireWidthGate(GTA4L_EMMC_BLOCK_WIDTHHOLD_GATE_MS)) {
		widthholdGateTimedOut = true;
		widthholdLatchFailure(
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_GATE, 0, 0,
		    nullptr);
		return false;
	}
	revertOk = widthholdAttemptRevert();
	IOLockUnlock(gate);
	if (!revertOk) {
		widthholdLatchFailure(
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_REVERT,
		    widthholdRevertStatus, 0, nullptr);
	}
	return revertOk;
}

void
Gta4lEmmcBlock::speedRecordHs(const struct gta4l_emmc_hs_result *hs)
{
	uint32_t control;

	if (hs == nullptr) {
		return;
	}
	control = (uint32_t)host.ops->read8(host.context,
	    GTA4L_EMMC_SPACE_SDHCI, GTA4L_EMMC_REG_HOST_CONTROL);
	IOLockLock(reportLock);
	speedControl = control & 0xffu;
	report.speed = 1u;
	report.speed_hsrb = hs->hs_before;
	report.speed_hsa = hs->hs_after;
	report.speed_rcg = hs->rcg_after &
	    (GTA4L_EMMC_RCG_SRC_SEL_MASK |
	    GTA4L_EMMC_RCG_SRC_DIV_MASK |
	    GTA4L_EMMC_RCG_MODE_MASK);
	report.speed_hispd = speedControl;
	IOLockUnlock(reportLock);
}

void
Gta4lEmmcBlock::speedRecordSwitch(const struct gta4l_emmc_bus_result *bus,
    uint32_t bits, bool fallback)
{
	if (bus == nullptr) {
		return;
	}
	IOLockLock(reportLock);
	report.speed = 1u;
	report.speed_wid = bits;
	report.speed_verified = bus->verified;
	report.speed_hb = bus->host_before;
	report.speed_ha = bus->host_after;
	report.speed_cmd6 = bus->cmd6_attempts;
	if (fallback) {
		report.speed_wfall = 1u;
	}
	IOLockUnlock(reportLock);
}

void
Gta4lEmmcBlock::speedRecordRevert()
{
	uint32_t mask = GTA4L_EMMC_RCG_SRC_SEL_MASK |
	    GTA4L_EMMC_RCG_SRC_DIV_MASK |
	    GTA4L_EMMC_RCG_MODE_MASK;

	IOLockLock(reportLock);
	report.speed = 1u;
	report.speed_revert = 1u;
	report.speed_rverified = speedRevert.verified;
	report.speed_rhb = speedRevert.host_before;
	report.speed_rha = speedRevert.host_after;
	report.speed_rcmd6 = speedRevert.cmd6_attempts;
	report.speed_rstatus = speedRecoverStatus;
	report.speed_hsrevert = ((speedRecoverStatus == GTA4L_EMMC_OK) &&
	    (speedRevert.hs_after == 0u)) ? 1u : 0u;
	report.speed_hsverified = speedRevert.verified;
	report.speed_rhsb = (speedHs.hs_after == 1u) ? 1u : 0u;
	report.speed_rhs = speedRevert.hs_after;
	report.speed_rclk = ((speedRevert.clock_result == GTA4L_EMMC_OK) &&
	    ((speedRevert.rcg_after & mask) ==
	    (GTA4L_EMMC_RCG_400K_CFG & mask))) ?
	    GTA4L_EMMC_BLOCK_CLOCK_HZ : 0u;
	if (speedRevert.verified == 1u) {
		speedClockHz = GTA4L_EMMC_BLOCK_CLOCK_HZ;
	}
	IOLockUnlock(reportLock);
}

void
Gta4lEmmcBlock::speedLatchFailure(uint32_t stage, int32_t status)
{
	IOLockLock(reportLock);
	if (speedFailStage == GTA4L_EMMC_BLOCK_SPEED_STAGE_NONE) {
		speedFailStage = stage;
		speedFailStatus = status;
		/* speedRecover() clears the core failure tuple; keep it for
		 * the panic line before that happens. */
		speedFailValid = host.fail_valid;
		speedFailIndex = host.fail_index;
		speedFailError = host.fail_error;
		speedFailNormal = host.fail_normal;
		speedFailPresent = host.fail_present;
		speedFailStep = host.fail_step;
	}
	report.speed = 1u;
	report.speed_fail_stage = speedFailStage;
	report.speed_fail_status = speedFailStatus;
	IOLockUnlock(reportLock);
}

bool
Gta4lEmmcBlock::speedRecover()
{
	bool revertOk;

	speedGateTimedOut = false;
	if (!acquireWidthGate(GTA4L_EMMC_BLOCK_WIDTHHOLD_GATE_MS)) {
		speedGateTimedOut = true;
		speedLatchFailure(GTA4L_EMMC_BLOCK_SPEED_STAGE_GATE, 0);
		return false;
	}
	bzero(&speedRevert, sizeof(speedRevert));
	speedRecoverStatus = gta4l_emmc_recover_width_and_timing(&host,
	    speedBaseline, &speedRevert,
	    GTA4L_EMMC_BLOCK_SPEED_RECOVER_MS);
	IOLockUnlock(gate);
	speedRecordRevert();
	revertOk = (speedRecoverStatus == GTA4L_EMMC_OK) &&
	    (speedRevert.verified == 1u) &&
	    (speedRevert.hs_after == 0u) &&
	    (host.bus_width == GTA4L_EMMC_EXT_CSD_BUS_WIDTH_1) &&
	    ((speedRevert.host_after &
	    (GTA4L_EMMC_HOST_CONTROL_4BIT |
	    GTA4L_EMMC_HOST_CONTROL_8BIT)) == 0u);
	if (!revertOk) {
		speedLatchFailure(GTA4L_EMMC_BLOCK_SPEED_STAGE_REVERT,
		    speedRecoverStatus);
	}
	return revertOk;
}

void
Gta4lEmmcBlock::speedFatal(uint32_t stage, int32_t status)
{
	speedLatchFailure(stage, status);
	online = false;
	(void)speedRecover();
	if (speedGateTimedOut) {
		panicWithReportNoGate();
	} else {
		panicWithReport();
	}
}

void
Gta4lEmmcBlock::releaseWidthholdMedia()
{
	if (widthholdBootOpen && (widthholdBoot != nullptr)) {
		widthholdBoot->close(widthholdClient, 0);
		widthholdBootOpen = false;
	}
	if (widthholdClient != nullptr) {
		widthholdClient->release();
		widthholdClient = nullptr;
	}
	if (widthholdBoot != nullptr) {
		widthholdBoot->release();
		widthholdBoot = nullptr;
	}
	if (widthholdWhole != nullptr) {
		widthholdWhole->release();
		widthholdWhole = nullptr;
	}
}

void
Gta4lEmmcBlock::runWidthhold()
{
	uint32_t reason;
	uint32_t status = 0;
	uint64_t actual = 0;
	uint32_t subrequests = 0;
	uint32_t blocks = 0;
	uint32_t max = 0;
	bool shapeOk = false;
	uint32_t index;
	uint32_t passed = 0;
	uint32_t reads = 0;
	uint32_t totalBytes = 0;
	uint32_t totalBlocks = 0;
	uint32_t totalSubrequests = 0;
	uint32_t totalMax = 0;
	uint32_t mismatches = 0;
	uint32_t fails = 0;
	uint32_t foreign = 0;
	uint32_t budget = 0;
	uint32_t complete;
	uint64_t startOffset;
	uint8_t digest[32];
	uint8_t predigest[32];
	uint8_t *slice;
	bool revertOk;
	uint32_t cases;
	uint32_t windowIndex;
	uint32_t passes;
	uint32_t lastWindow;

	widthholdWhole = nullptr;
	widthholdBoot = nullptr;
	widthholdClient = nullptr;
	widthholdBootOpen = false;
	cases = widthholdCaseCount();
	IOLockLock(reportLock);
	widthholdActive = false;
	widthholdInFlight = false;
	widthholdObservedSubrequests = 0;
	widthholdObservedBlocks = 0;
	widthholdObservedMax = 0;
	widthholdObservedOrder = 0;
	widthholdObservedForeign = 0;
	widthholdCreditedC18 = 0;
	widthholdCreditedC18b = 0;
	widthholdCreditedStops = 0;
	widthholdStopFailures = 0;
	widthholdReadStart = 0;
	widthholdGateTimedOut = false;
	widthholdCaseIndex = 0;
	widthholdCaseStart = 0;
	widthholdCaseLength = 0;
	widthholdCaseSpan = 0;
	widthholdCaseBlocks = 0;
	widthholdCaseMax = 0;
	report.widthhold = 1u;
	report.widthpub = widthpubMode ? 1u : 0u;
	report.widthhold_cases = cases;
	report.widthhold_passed = 0;
	report.widthhold_failed = 0;
	report.widthhold_complete = 0;
	report.widthhold_reason = GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE;
	report.widthhold_switch = widthholdSwitch.requested;
	report.widthhold_verified = widthholdSwitch.verified;
	report.widthhold_hb = widthholdSwitch.host_before;
	report.widthhold_ha = widthholdSwitch.host_after;
	report.widthhold_rb = widthholdSwitch.switched;
	report.widthhold_cmd6 = widthholdSwitch.cmd6_attempts;
	report.widthhold_refs = 1u;
	report.widthhold_refbytes =
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BYTES;
	report.widthhold_refblocks =
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BLOCKS;
	report.widthhold_refstatus = (int32_t)widthholdRefStatus;
	report.widthhold_refchunks = widthholdRefChunks;
	report.widthhold_refstops = widthholdRefStops;
	report.widthhold_refstopfail = widthholdRefStopFail;
	memcpy(report.widthhold_refdigest, widthholdReferenceDigest,
	    sizeof(report.widthhold_refdigest));
	report.widthhold_limit = GTA4L_EMMC_BLOCK_MAX_BLOCKS;
	report.widthhold_segments = 1u;
	report.widthhold_capacity = capacityBlocks;
	report.widthhold_partbase = 0u;
	report.widthhold_partsize = 0u;
	report.widthhold_partro = 0u;
	report.widthhold_partdiag = 0u;
	IOLockUnlock(reportLock);

	if (reportCancel) {
		widthholdReportCancel();
		reason = GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_CANCEL;
	} else {
		reason = widthholdDiscoverMedia();
		if (reason == GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE) {
			if (widthpubMode) {
				/* Discovery proved exactly one whole media
				 * and one BOOT partition were published
				 * while the card and host were at 4-bit.
				 * This marker records publication, not
				 * qualification success. */
				IOLockLock(reportLock);
				report.widthpub_pub = 1u;
				IOLockUnlock(reportLock);
			}
			widthholdClient = new Gta4lEmmcWidthholdClient();
			if ((widthholdClient == nullptr) ||
			    !widthholdClient->init()) {
				if (widthholdClient != nullptr) {
					widthholdClient->release();
					widthholdClient = nullptr;
				}
				reason =
				    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_DESC;
			} else if (!widthholdBoot->open(widthholdClient, 0,
			    kIOStorageAccessReader)) {
				reason =
				    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_OPEN;
			} else {
				widthholdBootOpen = true;
				widthholdReadStart =
				    gta4l_emmc_platform_counter();
					for (index = 0;
					    index < cases;
					    index++) {
						if (reportCancel) {
							reason =
							    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_CANCEL;
							break;
						}
						if (widthholdElapsedMs() >=
						    GTA4L_EMMC_BLOCK_WIDTHHOLD_READ_BUDGET_MS) {
							budget = 1u;
							reason =
							    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_BUDGET;
							break;
						}
						windowIndex = widthpubMode ?
						    (index %
						    GTA4L_EMMC_BLOCK_WIDTHPUB_CASE_OFFSETS) :
						    index;
						startOffset =
						    (uint64_t)windowIndex *
						    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BYTES;
						slice = widthholdObserved +
						    startOffset;
						widthholdCaseIndex = index;
						widthholdCaseStart =
						    (uint32_t)startOffset;
						widthholdCaseLength =
						    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BYTES;
						widthholdCaseSpan =
						    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BYTES;
						widthholdCaseBlocks =
						    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BLOCKS;
						widthholdCaseMax =
						    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BLOCKS;
						reason = widthholdReadCase(
						    widthholdBoot, index,
						    slice, &status, &actual,
						    &subrequests, &blocks,
						    &max, &shapeOk);
						if ((reason ==
						    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE) ||
						    (reason ==
						    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_MATCH)) {
							if (reason ==
							    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE) {
								passed++;
							} else {
								mismatches++;
							}
						} else if (reason !=
						    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_ALLOC &&
						    reason !=
						    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_DESC) {
							fails = 1u;
						}
						if ((reason !=
						    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_ALLOC) &&
						    (reason !=
						    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_DESC)) {
							reads++;
						}
						if (actual >
						    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BYTES) {
							actual =
							    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BYTES;
						}
						totalBytes +=
						    (uint32_t)actual;
						totalBlocks += blocks;
						totalSubrequests +=
						    subrequests;
						if (max > totalMax) {
							totalMax = max;
						}
						if (actual ==
						    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BYTES) {
							gta4l_emmc_block_sha256(
							    slice,
							    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BYTES,
							    digest);
						} else {
							bzero(digest,
							    sizeof(digest));
						}
						gta4l_emmc_block_sha256(
						    widthholdReference +
						    startOffset,
						    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BYTES,
						    predigest);
						IOLockLock(reportLock);
						foreign +=
						    widthholdObservedForeign;
						report.widthhold_last_index =
						    index;
						report.widthhold_last_lba =
						    (uint32_t)(GTA4L_EMMC_BLOCK_WIDTHHOLD_LBA +
						    ((uint64_t)windowIndex *
						    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BLOCKS));
						report.widthhold_last_start =
						    (uint32_t)startOffset;
						report.widthhold_last_length =
						    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BYTES;
						report.widthhold_last_span =
						    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BYTES;
						report.widthhold_last_actual =
						    (uint32_t)actual;
						report.widthhold_last_status =
						    (int32_t)status;
						report.widthhold_last_subrequests =
						    subrequests;
						report.widthhold_last_blocks =
						    blocks;
						report.widthhold_last_max =
						    max;
						memcpy(
						    report.widthhold_last_digest,
						    digest,
						    sizeof(report.widthhold_last_digest));
						memcpy(
						    report.widthhold_last_predigest,
						    predigest,
						    sizeof(report.widthhold_last_predigest));
						report.widthhold_last_match =
						    (reason ==
						    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE) ?
						    1u : 0u;
						IOLockUnlock(reportLock);
						if (reason ==
						    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE) {
							continue;
						}
						widthholdLatchFailure(
						    reason, (int32_t)status,
						    actual,
						    (actual ==
						    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BYTES) ?
						    digest : nullptr);
						break;
					}
			}
		}
	}

	if (reportCancel) {
		IOLockLock(reportLock);
		report.widthhold_cancel = 1u;
		IOLockUnlock(reportLock);
		if (reason == GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE) {
			reason = GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_CANCEL;
		}
		widthholdLatchFailure(
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_CANCEL, 0, 0,
		    nullptr);
	}
	if (reason != GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE) {
		widthholdLatchFailure(reason, (int32_t)status, actual,
		    nullptr);
		online = false;
	}

	revertOk = false;
#ifdef GTA4L_EMMC_BLOCK_HOST_TEST
	if (gta4l_test_widthhold_hook != nullptr) {
		gta4l_test_widthhold_hook(
		    GTA4L_TEST_WIDTHHOLD_PHASE_BEFORE_REVERT);
	}
#endif
	if (!acquireWidthGate(GTA4L_EMMC_BLOCK_WIDTHHOLD_GATE_MS)) {
		widthholdGateTimedOut = true;
		widthholdLatchFailure(
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_GATE, 0, 0,
		    nullptr);
		if (reason == GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE) {
			reason = GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_GATE;
		}
		online = false;
	} else {
		revertOk = widthholdAttemptRevert();
		IOLockUnlock(gate);
		if (!revertOk) {
			widthholdLatchFailure(
			    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_REVERT,
			    widthholdRevertStatus, 0, nullptr);
			if (reason ==
			    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE) {
				reason =
				    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_REVERT;
			}
			online = false;
		}
	}
#ifdef GTA4L_EMMC_BLOCK_HOST_TEST
	if ((gta4l_test_widthhold_hook != nullptr) &&
	    !widthholdGateTimedOut) {
		gta4l_test_widthhold_hook(
		    GTA4L_TEST_WIDTHHOLD_PHASE_AFTER_REVERT);
	}
#endif
	if (reportCancel) {
		IOLockLock(reportLock);
		report.widthhold_cancel = 1u;
		IOLockUnlock(reportLock);
		if (reason == GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE) {
			reason = GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_CANCEL;
		}
		widthholdLatchFailure(
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_CANCEL, 0, 0,
		    nullptr);
	}
	releaseWidthholdMedia();
	if (reason != GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE) {
		online = false;
	}

	IOLockLock(reportLock);
	report.widthhold_reads = reads;
	report.widthhold_bytes = totalBytes;
	report.widthhold_blocks = totalBlocks;
	report.widthhold_subrequests = totalSubrequests;
	report.widthhold_max = totalMax;
	report.widthhold_c18 = widthholdCreditedC18;
	report.widthhold_stops = widthholdCreditedStops;
	report.widthhold_stopfail = widthholdStopFailures;
	report.widthhold_match =
	    ((reason == GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE) &&
	    (passed == cases)) ? 1u : 0u;
	report.widthhold_mismatch = mismatches;
	report.widthhold_fails = fails;
	report.widthhold_foreign = foreign;
	report.widthhold_budget = budget;
	report.widthhold_passed = passed;
	report.widthhold_failed =
	    (reason == GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE) ? 0u : 1u;
	report.widthhold_reason = widthholdFailStage;
	if ((reads == cases) &&
	    (fails == 0u)) {
		gta4l_emmc_block_sha256(widthholdObserved,
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BYTES,
		    widthholdObservedDigest);
	} else {
		bzero(widthholdObservedDigest,
		    sizeof(widthholdObservedDigest));
	}
	memcpy(report.widthhold_obsdigest, widthholdObservedDigest,
	    sizeof(report.widthhold_obsdigest));
	passes = widthpubMode ? GTA4L_EMMC_BLOCK_WIDTHPUB_PASSES : 1u;
	lastWindow = cases - 1u;
	if (widthpubMode) {
		lastWindow %= GTA4L_EMMC_BLOCK_WIDTHPUB_CASE_OFFSETS;
	}
	complete = ((report.widthhold == 1u) &&
	    (report.widthhold_cases == cases) &&
	    (report.widthhold_passed == cases) &&
	    (report.widthhold_failed == 0u) &&
	    (report.widthhold_reason ==
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE) &&
	    (report.widthhold_switch ==
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_BITS_4) &&
	    (report.widthhold_verified == 1u) &&
	    ((report.widthhold_hb &
	    (GTA4L_EMMC_HOST_CONTROL_4BIT |
	    GTA4L_EMMC_HOST_CONTROL_8BIT)) == 0u) &&
	    ((report.widthhold_ha &
	    (GTA4L_EMMC_HOST_CONTROL_4BIT |
	    GTA4L_EMMC_HOST_CONTROL_8BIT)) ==
	    GTA4L_EMMC_HOST_CONTROL_4BIT) &&
	    (report.widthhold_cmd6 == 1u) &&
	    (report.widthhold_refs == 1u) &&
	    (report.widthhold_refbytes ==
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BYTES) &&
	    (report.widthhold_refblocks ==
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BLOCKS) &&
	    (report.widthhold_refstatus == 0) &&
	    (report.widthhold_refchunks ==
	    ((GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BLOCKS +
	    GTA4L_EMMC_BLOCK_CHUNK_BLOCKS - 1u) /
	    GTA4L_EMMC_BLOCK_CHUNK_BLOCKS)) &&
	    (report.widthhold_refstops ==
	    ((GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BLOCKS +
	    GTA4L_EMMC_BLOCK_CHUNK_BLOCKS - 1u) /
	    GTA4L_EMMC_BLOCK_CHUNK_BLOCKS)) &&
	    (report.widthhold_refstopfail == 0u) &&
	    (report.widthhold_reads == cases) &&
	    (report.widthhold_bytes ==
	    (uint32_t)(GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BYTES *
	    passes)) &&
	    (report.widthhold_blocks ==
	    (uint32_t)(GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BLOCKS *
	    passes)) &&
	    (report.widthhold_subrequests == cases) &&
	    (report.widthhold_max ==
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BLOCKS) &&
	    (report.widthhold_c18 == cases) &&
	    (report.widthhold_stops == cases) &&
	    (report.widthhold_stopfail == 0u) &&
	    (report.widthhold_match == 1u) &&
	    (report.widthhold_mismatch == 0u) &&
	    (report.widthhold_fails == 0u) &&
	    (report.widthhold_foreign == 0u) &&
	    (report.widthhold_cancel == 0u) &&
	    (report.widthhold_budget == 0u) &&
	    (memcmp(report.widthhold_obsdigest,
	    report.widthhold_refdigest,
	    sizeof(report.widthhold_obsdigest)) == 0) &&
	    (report.widthhold_last_index ==
	    (cases - 1u)) &&
	    (report.widthhold_last_lba ==
	    (uint32_t)(GTA4L_EMMC_BLOCK_WIDTHHOLD_LBA +
	    ((uint64_t)lastWindow *
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BLOCKS))) &&
	    (report.widthhold_last_start ==
	    (lastWindow *
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BYTES)) &&
	    (report.widthhold_last_length ==
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BYTES) &&
	    (report.widthhold_last_span ==
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BYTES) &&
	    (report.widthhold_last_actual ==
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BYTES) &&
	    (report.widthhold_last_status == 0) &&
	    (report.widthhold_last_subrequests == 1u) &&
	    (report.widthhold_last_blocks ==
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BLOCKS) &&
	    (report.widthhold_last_max ==
	    GTA4L_EMMC_BLOCK_WIDTHHOLD_CASE_BLOCKS) &&
	    (report.widthhold_last_match == 1u) &&
	    (report.widthhold_revert == 1u) &&
	    (report.widthhold_rverified == 1u) &&
	    ((report.widthhold_rhb &
	    (GTA4L_EMMC_HOST_CONTROL_4BIT |
	    GTA4L_EMMC_HOST_CONTROL_8BIT)) ==
	    GTA4L_EMMC_HOST_CONTROL_4BIT) &&
	    ((report.widthhold_rha &
	    (GTA4L_EMMC_HOST_CONTROL_4BIT |
	    GTA4L_EMMC_HOST_CONTROL_8BIT)) == 0u) &&
	    (report.widthhold_rcmd6 >= 1u) &&
	    (report.widthhold_rcmd6 <= 2u) &&
	    (report.widthhold_rstatus == 0) &&
	    (report.widthhold_limit == GTA4L_EMMC_BLOCK_MAX_BLOCKS) &&
	    (report.widthhold_segments == 1u) &&
	    (report.widthhold_capacity == capacityBlocks) &&
	    (report.widthhold_partbase ==
	    (uint32_t)GTA4L_EMMC_BLOCK_PARTREAD_BOOT_BASE_BYTES) &&
	    (report.widthhold_partsize ==
	    (uint32_t)GTA4L_EMMC_BLOCK_PARTREAD_BOOT_SIZE_BYTES) &&
	    (report.widthhold_partro == 1u) &&
	    (!widthpubMode ||
	    ((report.widthpub == 1u) &&
	    (report.widthpub_pub == 1u) &&
	    (report.widthhold_partdiag == 0u))) &&
	    revertOk) ? 1u : 0u;
	report.widthhold_complete = complete;
	IOLockUnlock(reportLock);
	if (complete == 0u) {
		notifyOfflineOnce();
	}
	if (widthholdGateTimedOut) {
		panicWithReportNoGate();
	} else {
		panicWithReport();
	}
}

static uint32_t
speedStageForWidthholdReason(uint32_t reason)
{
	switch (reason) {
	case GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_MEDIA:
		return GTA4L_EMMC_BLOCK_SPEED_STAGE_MEDIA;
	case GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_PART:
		return GTA4L_EMMC_BLOCK_SPEED_STAGE_PART;
	case GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_ALLOC:
		return GTA4L_EMMC_BLOCK_SPEED_STAGE_ALLOCBUF;
	case GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_DESC:
		return GTA4L_EMMC_BLOCK_SPEED_STAGE_DESC;
	case GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_OPEN:
		return GTA4L_EMMC_BLOCK_SPEED_STAGE_OPEN;
	case GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_READ:
		return GTA4L_EMMC_BLOCK_SPEED_STAGE_READ;
	case GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_SHORT:
		return GTA4L_EMMC_BLOCK_SPEED_STAGE_SHORT;
	case GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_MATCH:
		return GTA4L_EMMC_BLOCK_SPEED_STAGE_MATCH;
	case GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_ORDER:
		return GTA4L_EMMC_BLOCK_SPEED_STAGE_ORDER;
	case GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_FOREIGN:
		return GTA4L_EMMC_BLOCK_SPEED_STAGE_FOREIGN;
	case GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_BUDGET:
		return GTA4L_EMMC_BLOCK_SPEED_STAGE_BUDGET;
	case GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_CANCEL:
		return GTA4L_EMMC_BLOCK_SPEED_STAGE_CANCEL;
	default:
		return GTA4L_EMMC_BLOCK_SPEED_STAGE_UNKNOWN;
	}
}

void
Gta4lEmmcBlock::runSpeed()
{
	uint32_t reason;
	uint32_t status = 0;
	uint64_t actual = 0;
	uint32_t subrequests = 0;
	uint32_t blocks = 0;
	uint32_t max = 0;
	bool shapeOk = false;
	bool revertOk;
	uint32_t index;
	uint32_t passIndex;
	uint32_t windowIndex;
	uint32_t passBytes;
	uint32_t requests = 0;
	uint32_t fails = 0;
	uint32_t cancel = 0;
	uint32_t budget = 0;
	uint32_t partial = 0;
	uint32_t published = 0;
	uint64_t passStart;
	uint64_t passTicks;
	uint64_t caseStart;
	uint8_t digest[32];
	uint8_t *slice;

	widthholdWhole = nullptr;
	widthholdBoot = nullptr;
	widthholdClient = nullptr;
	widthholdBootOpen = false;
	IOLockLock(reportLock);
	widthholdActive = false;
	widthholdInFlight = false;
	widthholdObservedSubrequests = 0;
	widthholdObservedBlocks = 0;
	widthholdObservedMax = 0;
	widthholdObservedOrder = 0;
	widthholdObservedForeign = 0;
	widthholdReadStart = 0;
	speedGateTimedOut = false;
	report.speed_req = 0;
	report.speed_fails = 0;
	report.speed_cancel = 0;
	report.speed_budget = 0;
	report.speed_partial = 0;
	report.speed_pub = 0;
	report.speed_partdiag = 0;
	report.speed_bytes1 = 0;
	report.speed_ticks1 = 0;
	report.speed_bytes2 = 0;
	report.speed_ticks2 = 0;
	report.speed_hz = (uint32_t)gta4l_emmc_platform_counter_hz();
	bzero(report.speed_dig1, sizeof(report.speed_dig1));
	bzero(report.speed_dig2, sizeof(report.speed_dig2));
	report.speedio_req = 0;
	report.speedio_blk = 0;
	report.speedio_inh = 0;
	report.speedio_cmd = 0;
	report.speedio_dat = 0;
	report.speedio_stop = 0;
	report.speedio_core = 0;
	report.speedio_bus = 0;
	report.speedio_io = 0;
	report.speedio_win = 0;
	IOLockUnlock(reportLock);
	speedTimingActive = false;
	speedCoreTicks = 0;
	speedBusTicks = 0;
	speedIoTicks = 0;
	host.timing_inhibit_ticks = 0;
	host.timing_command_ticks = 0;
	host.timing_data_ticks = 0;
	host.timing_stop_ticks = 0;
	host.timing_requests = 0;
	host.timing_blocks = 0;
	host.timing_capture = 0;

	if (reportCancel) {
		reason = GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_CANCEL;
		cancel = 1;
	} else {
		reason = widthholdDiscoverMedia();
		if (reason == GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE) {
			published = 1;
			widthholdClient = new Gta4lEmmcWidthholdClient();
			if ((widthholdClient == nullptr) ||
			    !widthholdClient->init()) {
				if (widthholdClient != nullptr) {
					widthholdClient->release();
					widthholdClient = nullptr;
				}
				reason =
				    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_DESC;
			} else if (!widthholdBoot->open(widthholdClient, 0,
			    kIOStorageAccessReader)) {
				reason =
				    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_OPEN;
			} else {
				widthholdBootOpen = true;
				widthholdReadStart =
				    gta4l_emmc_platform_counter();
				speedTimingActive = true;
				host.timing_capture = 1;
				for (passIndex = 0;
				    passIndex < GTA4L_EMMC_BLOCK_SPEED_PASSES;
				    passIndex++) {
					passBytes = 0;
					passStart =
					    gta4l_emmc_platform_counter();
					for (windowIndex = 0;
					    windowIndex <
					    GTA4L_EMMC_BLOCK_SPEED_CASE_OFFSETS;
					    windowIndex++) {
						if (reportCancel) {
							cancel = 1;
							reason =
							    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_CANCEL;
							break;
						}
						if (widthholdElapsedMs() >=
						    GTA4L_EMMC_BLOCK_SPEED_READ_BUDGET_MS) {
							budget = 1;
							reason =
							    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_BUDGET;
							break;
						}
						index = (passIndex *
						    GTA4L_EMMC_BLOCK_SPEED_CASE_OFFSETS) +
						    windowIndex;
						slice = speedWindow +
						    ((uint64_t)windowIndex *
						    GTA4L_EMMC_BLOCK_SPEED_CASE_BYTES);
						widthholdCaseIndex = index;
						widthholdCaseStart =
						    windowIndex *
						    GTA4L_EMMC_BLOCK_SPEED_CASE_BYTES;
						widthholdCaseLength =
						    GTA4L_EMMC_BLOCK_SPEED_CASE_BYTES;
						widthholdCaseSpan =
						    GTA4L_EMMC_BLOCK_SPEED_CASE_BYTES;
						widthholdCaseBlocks =
						    GTA4L_EMMC_BLOCK_SPEED_CASE_BLOCKS;
						widthholdCaseMax =
						    GTA4L_EMMC_BLOCK_SPEED_CASE_BLOCKS;
						caseStart =
						    gta4l_emmc_platform_counter();
						reason = widthholdReadCase(
						    widthholdBoot, index,
						    slice, &status, &actual,
						    &subrequests, &blocks,
						    &max, &shapeOk);
						if ((reason !=
						    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_ALLOC) &&
						    (reason !=
						    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_DESC)) {
							requests++;
							speedIoTicks +=
							    gta4l_emmc_platform_counter() -
							    caseStart;
						}
						if ((reason !=
						    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE) &&
						    (reason !=
						    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_ALLOC) &&
						    (reason !=
						    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_DESC)) {
							fails++;
						}
						if (actual >
						    GTA4L_EMMC_BLOCK_SPEED_CASE_BYTES) {
							actual =
							    GTA4L_EMMC_BLOCK_SPEED_CASE_BYTES;
						}
						passBytes += (uint32_t)actual;
						if ((actual !=
						    GTA4L_EMMC_BLOCK_SPEED_CASE_BYTES) ||
						    (reason ==
						    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_SHORT)) {
							partial = 1;
						}
						if (reason !=
						    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE) {
							break;
						}
					}
					passTicks =
					    gta4l_emmc_platform_counter() -
					    passStart;
					IOLockLock(reportLock);
					if (passIndex == 0u) {
						report.speed_bytes1 =
						    passBytes;
						report.speed_ticks1 =
						    passTicks;
					} else {
						report.speed_bytes2 =
						    passBytes;
						report.speed_ticks2 =
						    passTicks;
					}
					IOLockUnlock(reportLock);
					if (reason !=
					    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE) {
						break;
					}
					if ((windowIndex ==
					    GTA4L_EMMC_BLOCK_SPEED_CASE_OFFSETS) &&
					    (passBytes ==
					    GTA4L_EMMC_BLOCK_SPEED_WINDOW_BYTES)) {
						gta4l_emmc_block_sha256(
						    speedWindow,
						    GTA4L_EMMC_BLOCK_SPEED_WINDOW_BYTES,
						    digest);
						IOLockLock(reportLock);
						if (passIndex == 0u) {
							memcpy(
							    report.speed_dig1,
							    digest,
							    16u);
						} else {
							memcpy(
							    report.speed_dig2,
							    digest,
							    16u);
						}
						IOLockUnlock(reportLock);
					}
				}
			}
		}
	}

	if (reportCancel) {
		cancel = 1;
		if (reason == GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE) {
			reason = GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_CANCEL;
		}
	}
	if (reason != GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE) {
		speedLatchFailure(
		    speedStageForWidthholdReason(reason),
		    (int32_t)status);
		online = false;
	}

	speedTimingActive = false;
	host.timing_capture = 0;
	revertOk = speedRecover();
	if (!revertOk) {
		online = false;
	}
	releaseWidthholdMedia();

	IOLockLock(reportLock);
	report.speed_req = requests;
	report.speed_fails = fails;
	report.speed_cancel = cancel;
	report.speed_budget = budget;
	report.speed_partial = partial;
	report.speed_pub = published;
	report.speed_partdiag = report.widthhold_partdiag;
	report.speed_fail_stage = speedFailStage;
	report.speed_fail_status = speedFailStatus;
	report.speedio_req = (uint32_t)host.timing_requests;
	report.speedio_blk = (uint32_t)host.timing_blocks;
	report.speedio_inh = host.timing_inhibit_ticks;
	report.speedio_cmd = host.timing_command_ticks;
	report.speedio_dat = host.timing_data_ticks;
	report.speedio_stop = host.timing_stop_ticks;
	report.speedio_core = speedCoreTicks;
	report.speedio_bus = speedBusTicks;
	report.speedio_io = speedIoTicks;
	report.speedio_win = report.speed_ticks1 + report.speed_ticks2;
	IOLockUnlock(reportLock);

	if ((reason != GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE) ||
	    !revertOk) {
		notifyOfflineOnce();
	}
	if (speedGateTimedOut) {
		panicWithReportNoGate();
	} else {
		panicWithReport();
	}
}

void
Gta4lEmmcBlock::releaseBulkMedia()
{
	if (widthholdBootOpen && (widthholdBoot != nullptr)) {
		widthholdBoot->close(bulkClient, 0);
		widthholdBootOpen = false;
	}
	if (bulkClient != nullptr) {
		bulkClient->release();
		bulkClient = nullptr;
	}
	if (widthholdBoot != nullptr) {
		widthholdBoot->release();
		widthholdBoot = nullptr;
	}
	if (widthholdWhole != nullptr) {
		widthholdWhole->release();
		widthholdWhole = nullptr;
	}
	if (bulkReference != nullptr) {
		IOFreeContiguous(bulkReference,
		    GTA4L_EMMC_BLOCK_BULK_WINDOW_BYTES);
		bulkReference = nullptr;
	}
}

uint64_t
Gta4lEmmcBlock::bulkElapsedMs()
{
	uint64_t now = gta4l_emmc_platform_counter();
	uint64_t hz = gta4l_emmc_platform_counter_hz();
	uint64_t ticks_per_ms;

	if (hz == 0) {
		return 0;
	}
	ticks_per_ms = hz / 1000u;
	if (ticks_per_ms == 0) {
		ticks_per_ms = 1;
	}
	return (now - bulkReadStart) / ticks_per_ms;
}

bool
Gta4lEmmcBlock::bulkObserve(IOMemoryDescriptor *buffer, UInt64 block,
    UInt64 nblks)
{
	uint32_t tag;
	uint64_t end;

	if (!bulkMode || (buffer == nullptr)) {
		return false;
	}
	tag = (uint32_t)buffer->getTag();
	IOLockLock(reportLock);
	if (!bulkActive) {
		IOLockUnlock(reportLock);
		return false;
	}
	if ((tag == 0u) || (tag != bulkActiveTag) ||
	    (block != bulkActiveFirst) ||
	    (nblks != bulkActiveBlocks)) {
		if (bulkObservedForeign != 0xffffffffu) {
			bulkObservedForeign++;
		}
		IOLockUnlock(reportLock);
		return false;
	}
	end = (nblks > (~0ull - block)) ? ~0ull : (block + nblks);
	if (end > bulkActiveEnd) {
		if (bulkObservedForeign != 0xffffffffu) {
			bulkObservedForeign++;
		}
		IOLockUnlock(reportLock);
		return false;
	}
	if (bulkInFlight) {
		bulkObservedOrder = 1;
		IOLockUnlock(reportLock);
		return false;
	}
	bulkInFlight = true;
	if (bulkObservedSubrequests != 0xffffffffu) {
		bulkObservedSubrequests++;
	}
	if (nblks > 0xffffffffull) {
		bulkObservedBlocks = 0xffffffffu;
	} else if (bulkObservedBlocks <=
	    (0xffffffffu - (uint32_t)nblks)) {
		bulkObservedBlocks += (uint32_t)nblks;
	} else {
		bulkObservedBlocks = 0xffffffffu;
	}
	if (nblks > 0xffffffffull) {
		bulkObservedMax = 0xffffffffu;
	} else if ((uint32_t)nblks > bulkObservedMax) {
		bulkObservedMax = (uint32_t)nblks;
	}
	IOLockUnlock(reportLock);
	return true;
}

bool
Gta4lEmmcBlock::bulkRead(IOMedia *boot, uint64_t firstBlock,
    uint64_t byteOffset, uint32_t length, uint32_t blocks,
    uint32_t tag, struct gta4l_emmc_bulk_result *result)
{
	uint32_t observedSubrequests;
	uint32_t observedBlocks;
	uint32_t observedMax;
	uint32_t observedOrder;
	uint32_t observedForeign;
	bool ran;

	if ((boot == nullptr) || (bulkClient == nullptr) ||
	    (result == nullptr)) {
		return false;
	}
	IOLockLock(reportLock);
	bulkActive = true;
	bulkInFlight = false;
	bulkActiveTag = tag;
	bulkActiveFirst = firstBlock;
	bulkActiveEnd = firstBlock + blocks;
	bulkActiveBlocks = blocks;
	bulkObservedSubrequests = 0;
	bulkObservedBlocks = 0;
	bulkObservedMax = 0;
	bulkObservedOrder = 0;
	bulkObservedForeign = 0;
	IOLockUnlock(reportLock);
	ran = bulkClient->run(boot, byteOffset, length, tag, result);
	IOLockLock(reportLock);
	bulkActive = false;
	bulkInFlight = false;
	observedSubrequests = bulkObservedSubrequests;
	observedBlocks = bulkObservedBlocks;
	observedMax = bulkObservedMax;
	observedOrder = bulkObservedOrder;
	observedForeign = bulkObservedForeign;
	IOLockUnlock(reportLock);
	if (!ran || (result->reason !=
	    GTA4L_EMMC_BLOCK_BULK_STAGE_NONE) ||
	    (result->status != kIOReturnSuccess) ||
	    (result->actual != (UInt64)length)) {
		return false;
	}
	if ((observedSubrequests != 1u) ||
	    (observedBlocks != blocks) ||
	    (observedMax != blocks) || (observedOrder != 0u) ||
	    (observedForeign != 0u)) {
		result->reason = GTA4L_EMMC_BLOCK_BULK_STAGE_SHAPE;
		return false;
	}
	return true;
}

#ifdef GTA4L_EMMC_BLOCK_HOST_TEST
extern "C" void gta4l_test_adma_set_buffer(void *buffer, uint32_t bytes);
#endif

bool
Gta4lEmmcBlock::dmaAllocate()
{
	IOPhysicalAddress physical;
	IOByteCount segment = 0;

	dmaRelease();
	dmaTable = (uint8_t *)IOMallocAligned(PAGE_SIZE, PAGE_SIZE);
	dmaBuffer = (uint8_t *)IOMallocContiguous(
	    GTA4L_EMMC_BLOCK_BULK_CHUNK_BYTES + PAGE_SIZE, PAGE_SIZE,
	    nullptr);
	dmaPio = (uint8_t *)IOMallocContiguous(
	    GTA4L_EMMC_BLOCK_BULK_CHUNK_BYTES, PAGE_SIZE, nullptr);
	if ((dmaTable == nullptr) || (dmaBuffer == nullptr) ||
	    (dmaPio == nullptr)) {
		dmaRelease();
		return false;
	}
	dmaTableDescriptor = IOMemoryDescriptor::withAddress(dmaTable,
	    PAGE_SIZE, kIODirectionOut);
	/* Cover the canary page too: the cache Store/Flush must include the
	 * whole allocation, not only the transferred bytes. */
	dmaBufferDescriptor = IOMemoryDescriptor::withAddress(dmaBuffer,
	    GTA4L_EMMC_BLOCK_BULK_CHUNK_BYTES + PAGE_SIZE, kIODirectionIn);
	if ((dmaTableDescriptor == nullptr) ||
	    (dmaBufferDescriptor == nullptr)) {
		dmaRelease();
		return false;
	}
	if (dmaTableDescriptor->prepare(kIODirectionOut) != kIOReturnSuccess) {
		dmaRelease();
		return false;
	}
	dmaTablePrepared = true;
	physical = dmaTableDescriptor->getPhysicalSegment(0, &segment,
	    kIOMemoryMapperNone);
	if ((physical == 0) || (segment < PAGE_SIZE) ||
	    ((uint64_t)physical + PAGE_SIZE > 0x100000000ULL)) {
		dmaRelease();
		return false;
	}
	dmaTablePhysical = (uint32_t)physical;
	if (dmaBufferDescriptor->prepare(kIODirectionIn) != kIOReturnSuccess) {
		dmaRelease();
		return false;
	}
	dmaBufferPrepared = true;
	physical = dmaBufferDescriptor->getPhysicalSegment(0, &segment,
	    kIOMemoryMapperNone);
	if ((physical == 0) ||
	    (segment < GTA4L_EMMC_BLOCK_BULK_CHUNK_BYTES + PAGE_SIZE) ||
	    ((uint64_t)physical + GTA4L_EMMC_BLOCK_BULK_CHUNK_BYTES +
	    PAGE_SIZE > 0x100000000ULL)) {
		dmaRelease();
		return false;
	}
	dmaBufferPhysical = (uint32_t)physical;
	return true;
}

void
Gta4lEmmcBlock::dmaRelease()
{
	if (dmaTableDescriptor != nullptr) {
		if (dmaTablePrepared) {
			(void)dmaTableDescriptor->complete(kIODirectionOut);
			dmaTablePrepared = false;
		}
		dmaTableDescriptor->release();
		dmaTableDescriptor = nullptr;
	}
	if (dmaBufferDescriptor != nullptr) {
		if (dmaBufferPrepared) {
			(void)dmaBufferDescriptor->complete(kIODirectionIn);
			dmaBufferPrepared = false;
		}
		dmaBufferDescriptor->release();
		dmaBufferDescriptor = nullptr;
	}
	if (dmaTable != nullptr) {
		IOFreeAligned(dmaTable, PAGE_SIZE);
		dmaTable = nullptr;
	}
	if (dmaBuffer != nullptr) {
		IOFreeContiguous(dmaBuffer,
		    GTA4L_EMMC_BLOCK_BULK_CHUNK_BYTES + PAGE_SIZE);
		dmaBuffer = nullptr;
	}
	if (dmaPio != nullptr) {
		IOFreeContiguous(dmaPio,
		    GTA4L_EMMC_BLOCK_BULK_CHUNK_BYTES);
		dmaPio = nullptr;
	}
}

bool
Gta4lEmmcBlock::dmaCacheStore(uint32_t bytes)
{
	IOReturn rc;

	if ((dmaTableDescriptor == nullptr) ||
	    (dmaBufferDescriptor == nullptr) || (bytes == 0u) ||
	    (bytes > GTA4L_EMMC_BLOCK_BULK_CHUNK_BYTES)) {
		return false;
	}
	/* Clean the descriptor table so the controller fetches the built
	 * entries, then clean the data buffer and its canary page. Store
	 * pushes CPU lines to DRAM; the controller is not dma-coherent. */
	rc = dmaTableDescriptor->performOperation(
	    kIOMemoryIncoherentIOStore, 0, PAGE_SIZE);
	if (rc != kIOReturnSuccess) {
		return false;
	}
	report.dma_cache |= GTA4L_EMMC_BLOCK_DMA_CACHE_TABLE_STORE;
	rc = dmaBufferDescriptor->performOperation(
	    kIOMemoryIncoherentIOStore, 0, (IOByteCount)bytes);
	if (rc != kIOReturnSuccess) {
		return false;
	}
	report.dma_cache |= GTA4L_EMMC_BLOCK_DMA_CACHE_BUFFER_STORE;
	return true;
}

bool
Gta4lEmmcBlock::dmaCacheFlush(uint32_t bytes)
{
	IOReturn rc;

	if ((dmaBufferDescriptor == nullptr) || (bytes == 0u) ||
	    (bytes > GTA4L_EMMC_BLOCK_BULK_CHUNK_BYTES)) {
		return false;
	}
	/* Flush invalidates the CPU's clean lines for the data and canary
	 * pages so the comparison reads what the controller wrote. The
	 * table is not flushed: the failure report must keep the CPU-side
	 * image even if the Store was dropped. */
	rc = dmaBufferDescriptor->performOperation(
	    kIOMemoryIncoherentIOFlush, 0, (IOByteCount)bytes);
	if (rc != kIOReturnSuccess) {
		return false;
	}
	report.dma_cache |= GTA4L_EMMC_BLOCK_DMA_CACHE_BUFFER_FLUSH;
	return true;
}

void
Gta4lEmmcBlock::dmaDiagCapture(
    const struct gta4l_emmc_adma_result *result)
{
	uint64_t words[4];

	report.dma_diag = 1u;
	report.dma_tp = dmaTablePhysical;
	report.dma_bp = dmaBufferPhysical;
	report.dma_ent = dmaEntries;
	report.dma_db = dmaEntries * 8u;
	if (result != nullptr) {
		report.dma_err = result->error;
		report.dma_nrm = result->normal;
		report.dma_ps = result->present;
		report.dma_hc1 = result->command_host_control;
		report.dma_hc2 = result->command_host_control2;
		report.dma_sa0 = result->command_adma_address;
	}
	memset(words, 0, sizeof(words));
	if (dmaTable != nullptr) {
		memcpy(words, dmaTable, sizeof(words));
	}
	report.dma_d0 = words[0];
	report.dma_d1 = words[1];
	report.dma_d2 = words[2];
	report.dma_d3 = words[3];
}

bool
Gta4lEmmcBlock::dmaRead(uint32_t lba, uint32_t blocks, uint32_t bytes)
{
	bool ok;

	if (gate == nullptr) {
		return false;
	}
	IOLockLock(gate);
	ok = dmaReadLocked(lba, blocks, bytes);
	IOLockUnlock(gate);
	return ok;
}

bool
Gta4lEmmcBlock::dmaReadLocked(uint32_t lba, uint32_t blocks, uint32_t bytes)
{
	struct gta4l_emmc_adma_result result;
	uint64_t start;
	uint64_t elapsed;
	uint32_t entries;
	int rc;

	if ((dmaTable == nullptr) || (dmaBuffer == nullptr) ||
	    (dmaBufferDescriptor == nullptr) ||
	    (dmaTableDescriptor == nullptr) ||
	    (bytes == 0u) || (bytes > GTA4L_EMMC_BLOCK_BULK_CHUNK_BYTES)) {
		return false;
	}
#ifdef GTA4L_EMMC_BLOCK_HOST_TEST
	/* One gate owns every controller command. Record the lock depth at
	 * the transfer so a caller that forgets the gate is visible. */
	gta4l_test.dma_lock_depth = gta4l_test.lock_depth;
	if (gta4l_test.lock_depth == 0) {
		gta4l_test.dma_lock_violations++;
	}
#endif
	report.dma_diag = 0u;
	report.dma_cache = 0u;
	entries = gta4l_emmc_block_adma_build(dmaTable,
	    GTA4L_EMMC_BLOCK_DMA_TABLE_BYTES, dmaBufferPhysical, bytes,
	    GTA4L_EMMC_BLOCK_DMA_MAX_ENTRY_BYTES);
	if (entries == 0u) {
		report.dma_stage = GTA4L_EMMC_BLOCK_DMA_STAGE_TABLE;
		return false;
	}
	dmaEntries = entries;
#ifdef GTA4L_EMMC_BLOCK_HOST_TEST
	gta4l_test_adma_set_buffer(dmaBuffer, bytes);
#endif
	if (!dmaCacheStore(bytes)) {
		dmaFails++;
		report.dma_stage = GTA4L_EMMC_BLOCK_DMA_STAGE_CACHE;
		dmaDiagCapture(nullptr);
		return false;
	}
	start = gta4l_emmc_platform_counter();
	rc = gta4l_emmc_read_multi_adma(&host, lba, blocks,
	    dmaTablePhysical, entries * 8u, &result);
	elapsed = gta4l_emmc_platform_counter() - start;
	irqReport(false);
	if ((rc == GTA4L_EMMC_OK) &&
	    (result.completed_blocks == blocks) && !dmaCacheFlush(bytes)) {
		dmaFails++;
		report.dma_stage = GTA4L_EMMC_BLOCK_DMA_STAGE_CACHE;
		dmaDiagCapture(&result);
		dmaDat += elapsed;
		return false;
	}
	dmaDat += elapsed;
	if ((rc != GTA4L_EMMC_OK) ||
	    (result.completed_blocks != blocks)) {
		dmaFails++;
		report.dma_stage = (rc == GTA4L_EMMC_OK) ?
		    GTA4L_EMMC_BLOCK_DMA_STAGE_SHORT :
		    GTA4L_EMMC_BLOCK_DMA_STAGE_READ;
		report.dma_ast = result.adma_error;
		report.dma_aaddr = result.adma_address;
		report.dma_desc = result.fail_desc;
		dmaDiagCapture(&result);
		return false;
	}
	return true;
}

bool
Gta4lEmmcBlock::dmaCompare()
{
	uint64_t windowBlock = 0;
	uint32_t chunk;
	uint32_t index;
	uint32_t lba;
	uint32_t blocks;
	uint32_t bytes;
	uint32_t canary;
	uint32_t cases[GTA4L_EMMC_BLOCK_DMA_COMPARE_CASES][2];
	int multiRc;

	cases[0][0] = GTA4L_EMMC_BLOCK_WIDTHHOLD_LBA;
	cases[0][1] = GTA4L_EMMC_BLOCK_BULK_CHUNK_BLOCKS;
	chunk = GTA4L_EMMC_BLOCK_BULK_CHUNKS / 2u;
	cases[1][0] = GTA4L_EMMC_BLOCK_WIDTHHOLD_LBA +
	    chunk * GTA4L_EMMC_BLOCK_BULK_CHUNK_BLOCKS;
	cases[1][1] = GTA4L_EMMC_BLOCK_BULK_CHUNK_BLOCKS;
	cases[2][0] = GTA4L_EMMC_BLOCK_WIDTHHOLD_LBA +
	    (GTA4L_EMMC_BLOCK_BULK_CHUNKS - 1u) *
	    GTA4L_EMMC_BLOCK_BULK_CHUNK_BLOCKS;
	cases[2][1] = GTA4L_EMMC_BLOCK_BULK_CHUNK_BLOCKS;
	if (gta4l_emmc_block_bulk_window(
	    GTA4L_EMMC_BLOCK_BULK_ALIGNED_WINDOWS, &windowBlock) != 0) {
		return false;
	}
	cases[3][0] = GTA4L_EMMC_BLOCK_WIDTHHOLD_LBA +
	    (uint32_t)windowBlock;
	cases[3][1] = GTA4L_EMMC_BLOCK_BULK_WINDOW_BLOCKS;
	dmaCmpTotal = GTA4L_EMMC_BLOCK_DMA_COMPARE_CASES;
	dmaCmpPass = 0;
	for (index = 0; index < GTA4L_EMMC_BLOCK_DMA_COMPARE_CASES; index++) {
		lba = cases[index][0];
		blocks = cases[index][1];
		bytes = blocks * GTA4L_EMMC_BLOCK_BYTES;
		/* The PIO reference read is a controller command too; take the
		 * same gate the DMA transfer uses. */
		IOLockLock(gate);
		multiRc = gta4l_emmc_read_multi(&host, lba, blocks, dmaPio);
		IOLockUnlock(gate);
		if (multiRc != GTA4L_EMMC_OK) {
			return false;
		}
		memset(dmaBuffer, 0xA5, bytes);
		memset(dmaBuffer + bytes, 0, PAGE_SIZE);
		/* Push the canary to DRAM before the transfer as the old
		 * bytes+PAGE_SIZE Store did, so an overrun cannot be hidden by a
		 * dirty cache line. Production reads skip this. */
		if (dmaBufferDescriptor != nullptr) {
			(void)dmaBufferDescriptor->performOperation(
			    kIOMemoryIncoherentIOStore, (IOByteCount)bytes,
			    PAGE_SIZE);
		}
		if (!dmaRead(lba, blocks, bytes)) {
			return false;
		}
		if (memcmp(dmaPio, dmaBuffer, bytes) != 0) {
			dmaFails++;
			return false;
		}
		/* Production reads flush only the transferred bytes; this
		 * diagnostic still checks the canary page, so invalidate it
		 * here to make a controller overrun visible. */
		if (dmaBufferDescriptor != nullptr) {
			(void)dmaBufferDescriptor->performOperation(
			    kIOMemoryIncoherentIOFlush, (IOByteCount)bytes,
			    PAGE_SIZE);
		}
		for (canary = 0; canary < PAGE_SIZE; canary++) {
			if (dmaBuffer[bytes + canary] != 0u) {
				dmaFails++;
				return false;
			}
		}
		dmaCmpPass++;
	}
	return true;
}

bool
Gta4lEmmcBlock::runSmmuGate()
{
	uint32_t scr0 = 0;
	uint32_t id0 = 0;
	uint32_t id1 = 0;
	uint32_t id2 = 0;
	uint32_t gfsr = 0;
	uint32_t gfsynr0 = 0;
	uint32_t nsmrg = 0;
	uint32_t index = 0;
	uint32_t smr = 0;
	uint32_t s2cr = 0;
	uint32_t cb = 0;
	uint32_t valid = 0;
	uint32_t matches = 0;
	uint32_t share = 0;
	uint32_t matchIndex = 0xffffffffu;
	uint32_t matchedSmr = 0;
	uint32_t lastSctlr = 0;
	uint32_t lastCbar = 0;
	bool cbCensus = false;
	uint32_t pgshift = 12u;
	uint32_t numpage = 0;
	uint32_t numcb = 0;
	uint32_t gr1 = 0;
	uint32_t cbBase = 0;
	uint32_t lastBase = 0;
	uint32_t lastIndex = 0;
	uint32_t layout = 0;
	uint32_t peer;
	uint32_t decision = GTA4L_EMMC_BLOCK_SMMU_DECISION_NONE;
	uint32_t smrValues[GTA4L_EMMC_BLOCK_SMMU_MAX_STREAMS];
	struct gta4l_emmc_block_smmu_cb_state cbState;
	bool matched = false;

	memset(&cbState, 0, sizeof(cbState));
	memset(smrValues, 0, sizeof(smrValues));
	IOLockLock(reportLock);
	report.smmu = 1u;
	report.smmu_stage = GTA4L_EMMC_BLOCK_SMMU_STAGE_PRE;
	report.smmu_scr0 = 0;
	report.smmu_id0 = 0;
	report.smmu_id1 = 0;
	report.smmu_id2 = 0;
	report.smmu_gfsr = 0;
	report.smmu_gfsynr0 = 0;
	report.smmu_nsmrg = 0;
	report.smmu_index = 0xffffffffu;
	report.smmu_smr = 0;
	report.smmu_s2cr = 0;
	report.smmu_cb = 0;
	report.smmu_decision = GTA4L_EMMC_BLOCK_SMMU_DECISION_NONE;
	report.smmu_cb_line = 0;
	report.smmu_valid = 0;
	report.smmu_matches = 0;
	report.smmu_share = 0;
	report.smmu_cbar = 0;
	report.smmu_sctlr = 0;
	report.smmu_tcr = 0;
	report.smmu_ttbr0 = 0;
	report.smmu_fsr = 0;
	report.smmu_last_index = 0;
	report.smmu_last_sctlr = 0;
	report.smmu_last_cbar = 0;
	report.smmu_pfsr = 0;
	report.smmu_pgfsr = 0;
	IOLockUnlock(reportLock);
	smmuCbBase = 0;
	smmuCbIndex = 0xffffffffu;
	/* Visible before the first SMMU access so an abort on the global
	 * page is identifiable from the boot log/panic context; the line
	 * below still carries the full register state when the read works. */
	IOLog("GTA4L-EMMC P5 SMMU: stage=pre\n");

	if (gta4l_emmc_platform_map_smmu(&platform) != 0) {
		decision = GTA4L_EMMC_BLOCK_SMMU_DECISION_MAP_FAIL;
		goto done;
	}

	IOLockLock(reportLock);
	report.smmu_stage = GTA4L_EMMC_BLOCK_SMMU_STAGE_READ;
	IOLockUnlock(reportLock);
	scr0 = gta4l_emmc_platform_smmu_read32(&platform,
	    GTA4L_EMMC_BLOCK_SMMU_REG_SCR0);
	id0 = gta4l_emmc_platform_smmu_read32(&platform,
	    GTA4L_EMMC_BLOCK_SMMU_REG_ID0);
	id1 = gta4l_emmc_platform_smmu_read32(&platform,
	    GTA4L_EMMC_BLOCK_SMMU_REG_ID1);
	id2 = gta4l_emmc_platform_smmu_read32(&platform,
	    GTA4L_EMMC_BLOCK_SMMU_REG_ID2);
	gfsr = gta4l_emmc_platform_smmu_read32(&platform,
	    GTA4L_EMMC_BLOCK_SMMU_REG_GFSR);
	gfsynr0 = gta4l_emmc_platform_smmu_read32(&platform,
	    GTA4L_EMMC_BLOCK_SMMU_REG_GFSYNR0);
	nsmrg = id0 & GTA4L_EMMC_BLOCK_SMMU_ID0_NUMSMRG_MASK;
	if (nsmrg > GTA4L_EMMC_BLOCK_SMMU_MAX_STREAMS) {
		nsmrg = GTA4L_EMMC_BLOCK_SMMU_MAX_STREAMS;
	}
	for (index = 0; index < nsmrg; index++) {
		smr = gta4l_emmc_platform_smmu_read32(&platform,
		    GTA4L_EMMC_BLOCK_SMMU_REG_SMR(index));
		smrValues[index] = smr;
		if ((smr & GTA4L_EMMC_BLOCK_SMMU_SMR_VALID) == 0u) {
			continue;
		}
		valid++;
		if (gta4l_emmc_block_smmu_match(
		    GTA4L_EMMC_BLOCK_SMMU_STREAM_ID, smr) != 0) {
			matches++;
			if (matchIndex == 0xffffffffu) {
				matchIndex = index;
				matchedSmr = smr;
			}
		}
	}
	matched = matches != 0u;
	if (matched) {
		s2cr = gta4l_emmc_platform_smmu_read32(&platform,
		    GTA4L_EMMC_BLOCK_SMMU_REG_S2CR(matchIndex));
		cb = s2cr & GTA4L_EMMC_BLOCK_SMMU_S2CR_CBNDX_MASK;
	}
	decision = gta4l_emmc_block_smmu_decide(scr0, s2cr,
	    matched ? 1 : 0);

	if (decision == GTA4L_EMMC_BLOCK_SMMU_DECISION_TRANSLATE) {
		/* The stream is routed to a context bank. Read the bank's
		 * type and state before any DMA; the read-only gate never
		 * writes an SMMU register. */
		cbCensus = true;
		pgshift = ((id1 & GTA4L_EMMC_BLOCK_SMMU_ID1_PAGESIZE) != 0u) ?
		    16u : 12u;
		numpage = 1u << (((id1 >>
		    GTA4L_EMMC_BLOCK_SMMU_ID1_NUMPAGENDXB_SHIFT) &
		    GTA4L_EMMC_BLOCK_SMMU_ID1_NUMPAGENDXB_MASK) + 1u);
		numcb = id1 & GTA4L_EMMC_BLOCK_SMMU_ID1_NUMCB_MASK;
		gr1 = 1u << pgshift;
		if ((numcb != 0u) && (cb < numcb)) {
			cbBase = (numpage + cb) << pgshift;
			lastIndex = numcb - 1u;
			lastBase = (numpage + lastIndex) << pgshift;
			layout = ((cbBase + 0x100u) <=
			    GTA4L_EMMC_PLATFORM_SMMU_WINDOW) &&
			    ((lastBase + 0x100u) <=
			    GTA4L_EMMC_PLATFORM_SMMU_WINDOW) &&
			    ((gr1 + 0x1000u) <=
			    GTA4L_EMMC_PLATFORM_SMMU_WINDOW);
		}
		if (layout != 0u) {
			IOLockLock(reportLock);
			report.smmu_stage =
			    GTA4L_EMMC_BLOCK_SMMU_STAGE_GR1_PRE;
			IOLockUnlock(reportLock);
			IOLog("GTA4L-EMMC P5 SMMU: stage=gr1-pre\n");
			cbState.cbar = gta4l_emmc_platform_smmu_read32(
			    &platform, gr1 + (cb << 2));
			cbState.cba2r = gta4l_emmc_platform_smmu_read32(
			    &platform, gr1 + 0x800u + (cb << 2));
			IOLockLock(reportLock);
			report.smmu_stage =
			    GTA4L_EMMC_BLOCK_SMMU_STAGE_CB_PRE;
			IOLockUnlock(reportLock);
			IOLog("GTA4L-EMMC P5 SMMU: stage=cb-pre\n");
			cbState.sctlr = gta4l_emmc_platform_smmu_read32(
			    &platform, cbBase +
			    GTA4L_EMMC_BLOCK_SMMU_CB_SCTLR);
			cbState.tcr2 = gta4l_emmc_platform_smmu_read32(
			    &platform, cbBase +
			    GTA4L_EMMC_BLOCK_SMMU_CB_TCR2);
			cbState.ttbr0 = gta4l_emmc_platform_smmu_read64(
			    &platform, cbBase +
			    GTA4L_EMMC_BLOCK_SMMU_CB_TTBR0);
			cbState.tcr = gta4l_emmc_platform_smmu_read32(
			    &platform, cbBase +
			    GTA4L_EMMC_BLOCK_SMMU_CB_TCR);
			cbState.mair0 = gta4l_emmc_platform_smmu_read32(
			    &platform, cbBase +
			    GTA4L_EMMC_BLOCK_SMMU_CB_MAIR0);
			cbState.fsr = gta4l_emmc_platform_smmu_read32(
			    &platform, cbBase +
			    GTA4L_EMMC_BLOCK_SMMU_CB_FSR);
			cbState.far = gta4l_emmc_platform_smmu_read64(
			    &platform, cbBase +
			    GTA4L_EMMC_BLOCK_SMMU_CB_FAR);
			cbState.fsynr0 = gta4l_emmc_platform_smmu_read32(
			    &platform, cbBase +
			    GTA4L_EMMC_BLOCK_SMMU_CB_FSYNR0);
			lastSctlr = gta4l_emmc_platform_smmu_read32(
			    &platform, lastBase +
			    GTA4L_EMMC_BLOCK_SMMU_CB_SCTLR);
			lastCbar = gta4l_emmc_platform_smmu_read32(
			    &platform, gr1 + (lastIndex << 2));
			/* Count every stream that shares this bank; a write
			 * rung must not repoint a bank another master uses. */
			for (index = 0; index < nsmrg; index++) {
				if ((smrValues[index] &
				    GTA4L_EMMC_BLOCK_SMMU_SMR_VALID) == 0u) {
					continue;
				}
				peer = gta4l_emmc_platform_smmu_read32(
				    &platform,
				    GTA4L_EMMC_BLOCK_SMMU_REG_S2CR(index));
				if (((peer &
				    GTA4L_EMMC_BLOCK_SMMU_S2CR_CBNDX_MASK) ==
				    cb) &&
				    (((peer >>
				    GTA4L_EMMC_BLOCK_SMMU_S2CR_TYPE_SHIFT) &
				    GTA4L_EMMC_BLOCK_SMMU_S2CR_TYPE_MASK) ==
				    GTA4L_EMMC_BLOCK_SMMU_TYPE_TRANSLATE)) {
					share++;
				}
			}
			smmuCbBase = cbBase;
			smmuCbIndex = cb;
			decision = gta4l_emmc_block_smmu_decide_cb(matches,
			    layout, gfsr, &cbState);
		} else {
			decision = GTA4L_EMMC_BLOCK_SMMU_DECISION_LAYOUT;
		}
	}

done:
	IOLockLock(reportLock);
	report.smmu_stage = GTA4L_EMMC_BLOCK_SMMU_STAGE_DONE;
	report.smmu_scr0 = scr0;
	report.smmu_id0 = id0;
	report.smmu_id1 = id1;
	report.smmu_id2 = id2;
	report.smmu_gfsr = gfsr;
	report.smmu_gfsynr0 = gfsynr0;
	report.smmu_nsmrg = nsmrg;
	report.smmu_index = matchIndex;
	report.smmu_smr = matchedSmr;
	report.smmu_s2cr = s2cr;
	report.smmu_cb = cb;
	report.smmu_valid = valid;
	report.smmu_matches = matches;
	report.smmu_share = share;
	report.smmu_cb_line = cbCensus ? 1u : 0u;
	report.smmu_cbar = cbState.cbar;
	report.smmu_sctlr = cbState.sctlr;
	report.smmu_tcr = cbState.tcr;
	report.smmu_ttbr0 = cbState.ttbr0;
	report.smmu_fsr = cbState.fsr;
	report.smmu_last_index = lastIndex;
	report.smmu_last_sctlr = lastSctlr;
	report.smmu_last_cbar = lastCbar;
	report.smmu_decision = decision;
	IOLockUnlock(reportLock);
	return (decision == GTA4L_EMMC_BLOCK_SMMU_DECISION_BYPASS) ||
	    (decision == GTA4L_EMMC_BLOCK_SMMU_DECISION_CB_OFF);
}

bool
Gta4lEmmcBlock::runSmmuPostDma()
{
	uint32_t fsr;
	uint32_t gfsr;

	if (smmuCbBase == 0u) {
		return true;
	}
	fsr = gta4l_emmc_platform_smmu_read32(&platform,
	    smmuCbBase + GTA4L_EMMC_BLOCK_SMMU_CB_FSR);
	gfsr = gta4l_emmc_platform_smmu_read32(&platform,
	    GTA4L_EMMC_BLOCK_SMMU_REG_GFSR);
	IOLockLock(reportLock);
	report.smmu_pfsr = fsr;
	report.smmu_pgfsr = gfsr;
	IOLockUnlock(reportLock);
	/* FORMAT [10:9] is descriptor metadata, not a fault; use the
	 * mainline ARM_SMMU_CB_FSR_FAULT mask. */
	return ((fsr & GTA4L_EMMC_BLOCK_SMMU_FSR_FAULT) == 0u) &&
	    (gfsr == 0u);
}

static uint32_t
gta4l_windows_get_u32(const uint8_t *value)
{
	return (uint32_t)value[0] |
	    ((uint32_t)value[1] << 8) |
	    ((uint32_t)value[2] << 16) |
	    ((uint32_t)value[3] << 24);
}

static uint64_t
gta4l_windows_get_u64(const uint8_t *value)
{
	return (uint64_t)gta4l_windows_get_u32(value) |
	    ((uint64_t)gta4l_windows_get_u32(value + 4u) << 32);
}

/* One Apple_APFS partition type GUID, mixed-endian as stored in the GPT. */
static const uint8_t gta4l_windows_apfs_type[16] = {
	0xef, 0x57, 0x34, 0x7c, 0x00, 0x00, 0xaa, 0x11,
	0xaa, 0x11, 0x00, 0x30, 0x65, 0x43, 0xec, 0xac
};

/* Match the window's GPT to the first Apple_APFS partition and read the
 * APFS container UUID from its superblock. The first 1 MiB buffer always
 * covers the GPT and the container start for the board's images. */
static uint32_t
gta4l_windows_apfs(const uint8_t *header, uint32_t length,
    uint8_t uuid[GTA4L_EMMC_BLOCK_WINDOWS_UUID_BYTES])
{
	uint64_t entry_lba;
	uint64_t first;
	uint64_t offset;
	uint32_t count;
	uint32_t entry_size;
	uint32_t index;
	const uint8_t *entries;
	const uint8_t *container;

	if ((header == 0) || (uuid == 0) || (length < 1024u) ||
	    (memcmp(header + 512u, "EFI PART", 8u) != 0)) {
		return 0u;
	}
	entry_lba = gta4l_windows_get_u64(header + 512u + 72u);
	count = gta4l_windows_get_u32(header + 512u + 80u);
	entry_size = gta4l_windows_get_u32(header + 512u + 84u);
	if ((entry_size < 128u) || (entry_size > 4096u) || (count == 0u) ||
	    (count > 128u) || (entry_lba > (length / 512u))) {
		return 0u;
	}
	if ((entry_lba * 512u) + (uint64_t)count * entry_size > length) {
		return 0u;
	}
	entries = header + entry_lba * 512u;
	for (index = 0; index < count; index++) {
		const uint8_t *entry = entries + index * entry_size;

		if (memcmp(entry, gta4l_windows_apfs_type, 16u) != 0) {
			continue;
		}
		first = gta4l_windows_get_u64(entry + 32u);
		offset = first * 512u;
		if ((offset + 0x58u) > length) {
			return 0u;
		}
		container = header + offset;
		if (memcmp(container + 32u, "NXSB", 4u) != 0) {
			return 0u;
		}
		memcpy(uuid, container + 0x48u,
		    GTA4L_EMMC_BLOCK_WINDOWS_UUID_BYTES);
		return 1u;
	}
	return 0u;
}

bool
Gta4lEmmcBlock::windowsRead(IOMedia *media, uint64_t offset,
    uint32_t bytes, uint8_t *buffer)
{
	return windowsReadStatus(media, offset, bytes, buffer, nullptr,
	    nullptr);
}

bool
Gta4lEmmcBlock::windowsReadStatus(IOMedia *media, uint64_t offset,
    uint32_t bytes, uint8_t *buffer, IOReturn *statusOut,
    UInt64 *actualOut)
{
	IOMemoryDescriptor *descriptor;
	UInt64 actual = 0;
	IOReturn status;

	if (statusOut != nullptr) {
		*statusOut = kIOReturnBadArgument;
	}
	if (actualOut != nullptr) {
		*actualOut = 0;
	}
	if ((media == nullptr) || (buffer == nullptr) || (bytes == 0u)) {
		return false;
	}
	descriptor = IOMemoryDescriptor::withAddress(buffer, bytes,
	    kIODirectionIn);
	if (descriptor == nullptr) {
		return false;
	}
	status = media->read(this, offset, descriptor, nullptr, &actual);
	descriptor->release();
	if (statusOut != nullptr) {
		*statusOut = status;
	}
	if (actualOut != nullptr) {
		*actualOut = actual;
	}
	return (status == kIOReturnSuccess) && (actual == bytes);
}

uint64_t
Gta4lEmmcBlock::windowsElapsedMs(void)
{
	uint64_t now = gta4l_emmc_platform_counter();
	uint64_t hz = gta4l_emmc_platform_counter_hz();
	uint64_t ticks_per_ms;

	if (!windowsReadStarted || (hz == 0u)) {
		return 0;
	}
	ticks_per_ms = hz / 1000u;
	if (ticks_per_ms == 0u) {
		ticks_per_ms = 1u;
	}
	return (now - windowsReadStart) / ticks_per_ms;
}

bool
Gta4lEmmcBlock::windowsHashEdge(IOMedia *media, uint64_t offset,
    uint8_t digest[GTA4L_EMMC_BLOCK_WINDOWS_SHA256_BYTES],
    int32_t *reason)
{
	struct gta4l_emmc_block_sha256_ctx sha;
	uint32_t done = 0;
	uint32_t bytes;

	gta4l_emmc_block_sha256_init(&sha);
	while (done < GTA4L_EMMC_BLOCK_WINDOWS_HEADER_BYTES) {
		if (reportCancel) {
			*reason = GTA4L_EMMC_BLOCK_WINDOWS_REASON_CANCEL;
			return false;
		}
		if (windowsElapsedMs() >=
		    GTA4L_EMMC_BLOCK_WINDOWS_READ_BUDGET_MS) {
			*reason = GTA4L_EMMC_BLOCK_WINDOWS_REASON_BUDGET;
			return false;
		}
		bytes = GTA4L_EMMC_BLOCK_WINDOWS_HEADER_BYTES - done;
		if (bytes > GTA4L_EMMC_BLOCK_WINDOWS_CHUNK_BYTES) {
			bytes = GTA4L_EMMC_BLOCK_WINDOWS_CHUNK_BYTES;
		}
		if (!windowsRead(media, offset + done, bytes,
		    windowsChunk)) {
			*reason = GTA4L_EMMC_BLOCK_WINDOWS_REASON_READ;
			return false;
		}
		windowsReadChunks++;
		gta4l_emmc_block_sha256_update(&sha, windowsChunk, bytes);
		done += bytes;
	}
	gta4l_emmc_block_sha256_final(&sha, digest);
	*reason = GTA4L_EMMC_BLOCK_WINDOWS_REASON_NONE;
	return true;
}

static volatile uint64_t g_userdata_first_lba;
static volatile uint64_t g_userdata_blocks;
static volatile uint32_t g_userdata_valid;

extern "C" int gta4l_novatek_probe_line(char *out,
    unsigned int size);

extern "C" void
gta4l_emmc_userdata_bounds(uint64_t *first_lba, uint64_t *blocks,
    uint32_t *valid)
{
	if (first_lba != nullptr) {
		*first_lba = g_userdata_first_lba;
	}
	if (blocks != nullptr) {
		*blocks = g_userdata_blocks;
	}
	if (valid != nullptr) {
		*valid = g_userdata_valid;
	}
}

bool
Gta4lEmmcBlock::discoverUserdata(void)
{
	uint8_t pmbr[GTA4L_EMMC_BLOCK_BYTES];
	uint8_t header[GTA4L_EMMC_BLOCK_BYTES];
	uint8_t *array = nullptr;
	struct gta4l_emmc_block_gpt *gpt = nullptr;
	struct gta4l_emmc_block_gpt *backup = nullptr;
	struct gta4l_emmc_block_partmap_media match;
	uint64_t entry_lba = 0u;
	uint32_t slots = 0u;
	uint32_t index;
	uint32_t arrayBytes = 0u;
	uint32_t matches = 0u;
	uint64_t blocks;
	bool result = false;

	userdataValid = false;
	userdataFirstLba = 0;
	userdataBlocks = 0;
	userdataStage = 0;
	g_userdata_valid = 0u;
	g_userdata_first_lba = 0u;
	g_userdata_blocks = 0u;
#ifdef GTA4L_EMMC_BLOCK_HOST_TEST
	if (gta4l_test_userdata_override != 0) {
		userdataFirstLba = gta4l_test_userdata_first_lba;
		userdataBlocks = gta4l_test_userdata_blocks;
		userdataValid = true;
		g_userdata_first_lba = userdataFirstLba;
		g_userdata_blocks = userdataBlocks;
		g_userdata_valid = 1u;
		return true;
	}
#endif
	if ((gate == nullptr) || (capacityBlocks == 0u)) {
		return false;
	}
	userdataStage = 1;
	if ((gta4l_emmc_read_block(&host, 0u, pmbr) != GTA4L_EMMC_OK) ||
	    (gta4l_emmc_read_block(&host, 1u, header) != GTA4L_EMMC_OK)) {
		return false;
	}
	if ((gta4l_emmc_block_gpt_geometry(header, capacityBlocks, 1,
	    &entry_lba, &slots) == 0) || (slots == 0u) ||
	    (slots > GTA4L_EMMC_BLOCK_PARTMAP_MAX_SLOTS)) {
		return false;
	}
	arrayBytes = slots * GTA4L_EMMC_BLOCK_WINDOWS_ENTRY_BYTES;
	array = (uint8_t *)IOMallocAligned(arrayBytes, PAGE_SIZE);
	gpt = (struct gta4l_emmc_block_gpt *)IOMalloc(sizeof(*gpt));
	backup = (struct gta4l_emmc_block_gpt *)IOMalloc(sizeof(*backup));
	if ((array == nullptr) || (gpt == nullptr) || (backup == nullptr)) {
		goto out;
	}
	bzero(gpt, sizeof(*gpt));
	bzero(backup, sizeof(*backup));
	for (index = 0u;
	    index < arrayBytes / GTA4L_EMMC_BLOCK_BYTES; index++) {
		if (gta4l_emmc_read_block(&host, entry_lba + index,
		    array + index * GTA4L_EMMC_BLOCK_BYTES) !=
		    GTA4L_EMMC_OK) {
			goto out;
		}
	}
	if (gta4l_emmc_block_gpt_primary(pmbr, header, array,
	    capacityBlocks, gpt) == 0) {
		goto out;
	}
	if (gta4l_emmc_read_block(&host, (uint64_t)capacityBlocks - 1u,
	    header) != GTA4L_EMMC_OK) {
		goto out;
	}
	if ((gta4l_emmc_block_gpt_geometry(header, capacityBlocks, 0,
	    &entry_lba, &slots) == 0) || (slots == 0u) ||
	    (slots > GTA4L_EMMC_BLOCK_PARTMAP_MAX_SLOTS)) {
		goto out;
	}
	if (slots * GTA4L_EMMC_BLOCK_WINDOWS_ENTRY_BYTES > arrayBytes) {
		goto out;
	}
	for (index = 0u;
	    index < slots * GTA4L_EMMC_BLOCK_WINDOWS_ENTRY_BYTES /
	    GTA4L_EMMC_BLOCK_BYTES; index++) {
		if (gta4l_emmc_read_block(&host, entry_lba + index,
		    array + index * GTA4L_EMMC_BLOCK_BYTES) !=
		    GTA4L_EMMC_OK) {
			goto out;
		}
	}
	if (gta4l_emmc_block_gpt_backup(header, array, capacityBlocks,
	    gpt, backup) == 0) {
		goto out;
	}
	if ((gpt->pmbr == 0u) || (gpt->hdr == 0u) || (gpt->arr == 0u) ||
	    (gpt->bak == 0u) || (gpt->xcheck == 0u) ||
	    (gpt->reason != GTA4L_EMMC_BLOCK_PARTMAP_REASON_NONE)) {
		goto out;
	}
	/* The live layout comes from the table, not from a compile-time
	 * model: SM-T505N and SM-T500 place userdata's start differently and
	 * a larger eMMC moves its end. Require one entry with the canonical
	 * name, whole-block geometry and the partition ending at the GPT's
	 * last usable sector, which is where the store, its reserve and the
	 * log window are anchored. */
	bzero(&match, sizeof(match));
	if (!gta4l_emmc_block_gpt_find_named(gpt,
	    GTA4L_EMMC_BLOCK_USERDATA_NAME, &match, &matches) ||
	    (matches != 1u)) {
		goto out;
	}
	if (gta4l_emmc_block_partmap_media_check(match.base, match.size,
	    (uint64_t)capacityBlocks * GTA4L_EMMC_BLOCK_BYTES) != 0) {
		goto out;
	}
	blocks = match.size / GTA4L_EMMC_BLOCK_BYTES;
	if (((match.base / GTA4L_EMMC_BLOCK_BYTES) + blocks - 1u) !=
	    (uint64_t)gpt->last_usable) {
		goto out;
	}
	userdataFirstLba = match.base / GTA4L_EMMC_BLOCK_BYTES;
	userdataBlocks = blocks;
	userdataStage = 0;
	userdataValid = true;
	g_userdata_first_lba = userdataFirstLba;
	g_userdata_blocks = userdataBlocks;
	g_userdata_valid = 1u;
	IOLog("GTA4L-EMMC GPT: userdata=%llu+%llu slots=%u used=%u\n",
	    (unsigned long long)userdataFirstLba,
	    (unsigned long long)userdataBlocks, gpt->slots, gpt->used);
	/* The touch reader also needs super; a unit without it simply keeps
	 * the userdata container as its firmware source. */
	superValid = false;
	bzero(&match, sizeof(match));
	if (gta4l_emmc_block_gpt_find_named(gpt, "super", &match,
	    &matches) && (matches == 1u) && (match.size != 0u) &&
	    ((match.base % GTA4L_EMMC_STORE_BLOCK_BYTES) == 0u) &&
	    ((match.size % GTA4L_EMMC_STORE_SECTOR_BYTES) == 0u)) {
		superFirstLba = match.base / GTA4L_EMMC_STORE_SECTOR_BYTES;
		superSectors = match.size / GTA4L_EMMC_STORE_SECTOR_BYTES;
		superValid = true;
		IOLog("GTA4L-TOUCHFW: super=%llu+%llu sectors\n",
		    (unsigned long long)superFirstLba,
		    (unsigned long long)superSectors);
	}
	result = true;
out:
	if (array != nullptr) {
		IOFreeAligned(array, arrayBytes);
	}
	if (gpt != nullptr) {
		IOFree(gpt, sizeof(*gpt));
	}
	if (backup != nullptr) {
		IOFree(backup, sizeof(*backup));
	}
	return result;
}


IOMedia *
Gta4lEmmcBlock::waitUserdataMedia(uint32_t *count, uint32_t *waitedMs,
    int32_t *reason)
{
	IOMedia *whole = nullptr;
	IOMedia *found;
	OSBoolean *writableProperty;
	OSString *contentProperty;
	uint32_t wholeCount = 0;
	uint32_t waited = 0;
	uint32_t partWaited = 0;
	uint32_t writable;
	uint32_t gptProbeValue = 0u;
	bool gptProbe;
	bool discovered;
	uint64_t wholeSize;

	*count = 0;
	*waitedMs = 0;
	*reason = GTA4L_EMMC_BLOCK_WINDOWS_REASON_NONE;
	gptProbe = PE_parse_boot_argn("gta4l-emmc-gpt", &gptProbeValue,
	    sizeof(gptProbeValue)) && (gptProbeValue == 1u);
	if (gate == nullptr) {
		*reason = GTA4L_EMMC_BLOCK_WINDOWS_REASON_MEDIA;
		return nullptr;
	}
	wholeSize = (uint64_t)capacityBlocks * GTA4L_EMMC_BLOCK_BYTES;
	while (waited < GTA4L_EMMC_BLOCK_WINDOWS_WHOLE_WAIT_MS) {
		if (reportCancel) {
			*reason = GTA4L_EMMC_BLOCK_WINDOWS_REASON_CANCEL;
			return nullptr;
		}
		wholeCount = 0;
		whole = findExactWholeMedia(&wholeCount);
		if (wholeCount > 1u) {
			if (whole != nullptr) {
				whole->release();
			}
			*reason = GTA4L_EMMC_BLOCK_WINDOWS_REASON_MEDIA;
			return nullptr;
		}
		if ((whole != nullptr) && (wholeCount == 1u)) {
			break;
		}
		if (whole != nullptr) {
			whole->release();
			whole = nullptr;
		}
		IOSleep(GTA4L_EMMC_BLOCK_WINDOWS_PART_STEP_MS);
		waited += GTA4L_EMMC_BLOCK_WINDOWS_PART_STEP_MS;
	}
	if (whole == nullptr) {
		*reason = GTA4L_EMMC_BLOCK_WINDOWS_REASON_MEDIA;
		*waitedMs = waited;
		return nullptr;
	}
	writableProperty = OSDynamicCast(OSBoolean,
	    whole->getProperty(kIOMediaWritableKey));
	if (writableProperty == nullptr) {
		whole->release();
		*reason = GTA4L_EMMC_BLOCK_WINDOWS_REASON_MEDIA;
		*waitedMs = waited;
		return nullptr;
	}
	writable = writableProperty->getValue() ? 1u : 0u;
	contentProperty = OSDynamicCast(OSString,
	    whole->getProperty(kIOMediaContentKey));
	copyContent(mediaContent, (contentProperty != nullptr) ?
	    contentProperty->getCStringNoCopy() : nullptr);
	IOLockLock(reportLock);
	report.media_valid = 1;
	report.whole = 1;
	report.base = 0;
	report.size = wholeSize;
	report.writable = writable;
	report.content = mediaContent;
	IOLockUnlock(reportLock);
	whole->release();
	if (gta4l_emmc_block_media_check(0, wholeSize, capacityBlocks, 1,
	    (int)writable) != 0) {
		*reason = GTA4L_EMMC_BLOCK_WINDOWS_REASON_MEDIA;
		*waitedMs = waited;
		return nullptr;
	}
	/* The partition is where the verified GPT says userdata is, not a
	 * compiled-in LBA. The scheme probes the same table through the same
	 * gate, so this read cannot interleave with its transfer. */
	IOLockLock(gate);
	discovered = discoverUserdata();
	IOLockUnlock(gate);
	if (gptProbe) {
		/* Stop on the GPT alone: a wiped or Android userdata still has
		 * the partition, and this personality must not need an
		 * installed iPadOS image. */
		panic("GTA4L-EMMC GPT: userdata=%llu+%llu valid=%u st=%u\n",
		    (unsigned long long)userdataFirstLba,
		    (unsigned long long)userdataBlocks,
		    userdataValid ? 1u : 0u, userdataStage);
		return nullptr;
	}
	if (!discovered) {
		*reason = GTA4L_EMMC_BLOCK_WINDOWS_REASON_MEDIA;
		*waitedMs = waited;
		return nullptr;
	}
	while (partWaited < GTA4L_EMMC_BLOCK_WINDOWS_PART_WAIT_MS) {
		if (reportCancel) {
			*reason = GTA4L_EMMC_BLOCK_WINDOWS_REASON_CANCEL;
			break;
		}
		*count = 0;
		found = findPartitionMedia(
		    userdataFirstLba * GTA4L_EMMC_BLOCK_BYTES,
		    userdataBlocks * GTA4L_EMMC_BLOCK_BYTES, count);
		if (*count > 1u) {
			if (found != nullptr) {
				found->release();
			}
			*reason = GTA4L_EMMC_BLOCK_WINDOWS_REASON_MEDIA;
			break;
		}
		if ((found != nullptr) && (*count == 1u)) {
			*waitedMs = waited + partWaited;
			return found;
		}
		if (found != nullptr) {
			found->release();
		}
		IOSleep(GTA4L_EMMC_BLOCK_WINDOWS_PART_STEP_MS);
		partWaited += GTA4L_EMMC_BLOCK_WINDOWS_PART_STEP_MS;
	}
	*waitedMs = waited + partWaited;
	if (*reason == GTA4L_EMMC_BLOCK_WINDOWS_REASON_NONE) {
		*reason = GTA4L_EMMC_BLOCK_WINDOWS_REASON_MEDIA;
	}
	return nullptr;
}

#if defined(XNU_OWNER_ROOT_AUDIT) && XNU_OWNER_ROOT_AUDIT
static Gta4lEmmcBlock *gta4l_root_summary_owner = nullptr;
#endif

bool
Gta4lEmmcBlock::runWindows()
{
	struct gta4l_emmc_block_manifest parsed;
	IOMedia *media;
	uint32_t count = 0;
	uint32_t index;
	uint32_t apfs = 0;
	uint32_t osIndex = GTA4L_EMMC_BLOCK_WINDOWS_MAX;
	uint8_t container[GTA4L_EMMC_BLOCK_WINDOWS_UUID_BYTES];
	uint8_t digests[GTA4L_EMMC_BLOCK_WINDOWS_MAX][2]
	    [GTA4L_EMMC_BLOCK_WINDOWS_SHA256_BYTES];
	uint64_t offset;
	uint64_t length;
	int32_t reason = GTA4L_EMMC_BLOCK_WINDOWS_REASON_NONE;
	Gta4lEmmcBlock *pending[GTA4L_EMMC_BLOCK_WINDOWS_MAX] = {};
	bool attached[GTA4L_EMMC_BLOCK_WINDOWS_MAX] = {};
	bool started[GTA4L_EMMC_BLOCK_WINDOWS_MAX] = {};
	uint32_t mediaFound[GTA4L_EMMC_BLOCK_WINDOWS_MAX] = {};
	uint32_t order[GTA4L_EMMC_BLOCK_WINDOWS_MAX] = {};
	uint32_t planCount = 0;
	uint32_t published = 0;
	uint32_t partWaited = 0;
	uint32_t phase = GTA4L_EMMC_BLOCK_WINDOWS_PHASE_NONE;
	uint32_t publishError = GTA4L_EMMC_BLOCK_WINDOWS_PUBLISH_NONE;
	uint8_t volumeUuid[GTA4L_EMMC_BLOCK_WINDOWS_UUID_BYTES];
	uint8_t systemVolumeUuid[GTA4L_EMMC_BLOCK_WINDOWS_UUID_BYTES];
	bool volumeUuidValid = false;
	bool systemVolumeUuidValid = false;
	uint32_t failSlot = 0xffffffffu;
	uint32_t failDiag = 0u;
	uint32_t mediaDiag = 0u;
	uint32_t mediaPolls = 0u;
	uint32_t mediaWaitMs = 0u;
	uint32_t dmaActive = 0u;
	bool readTimed = false;

	gptLineExit = false;
	bzero(volumeUuid, sizeof(volumeUuid));
	bzero(systemVolumeUuid, sizeof(systemVolumeUuid));
	bzero(&parsed, sizeof(parsed));
	bzero(container, sizeof(container));
	bzero(digests, sizeof(digests));
	IOLockLock(reportLock);
	report.windows = 1u;
	report.windows_valid = 0u;
	report.windows_reason = GTA4L_EMMC_BLOCK_WINDOWS_REASON_NONE;
	report.windows_count = 0u;
	report.windows_image_bytes = 0u;
	report.windows_match_count = 0u;
	report.windows_partition_wait_ms = 0u;
	report.windows_read_ms = 0u;
	report.windows_read_chunks = 0u;
	report.windows_dma = 0u;
	bzero(report.windows_manifest_digest,
	    sizeof(report.windows_manifest_digest));
	bzero(report.windows_entry, sizeof(report.windows_entry));
	bzero(report.windows_header_digest,
	    sizeof(report.windows_header_digest));
	report.windows_apfs = 0u;
	bzero(report.windows_container_uuid,
	    sizeof(report.windows_container_uuid));
	bzero(report.windows_volume_uuid,
	    sizeof(report.windows_volume_uuid));
	bzero(report.windows_system_volume_uuid,
	    sizeof(report.windows_system_volume_uuid));
	report.windows_phase = GTA4L_EMMC_BLOCK_WINDOWS_PHASE_NONE;
	report.windows_published = 0u;
	report.windows_publish_error =
	    GTA4L_EMMC_BLOCK_WINDOWS_PUBLISH_NONE;
	report.windows_fail_slot = 0xffffffffu;
	report.windows_fail_diag = 0u;
	report.windows_media_polls = 0u;
	report.windows_media_wait_ms = 0u;
	bzero(report.windows_media, sizeof(report.windows_media));
	IOLockUnlock(reportLock);

	/* The verify rung loads 73.3 MB of signed tables. The PIO path moves
	 * about 2.9 MB/s, which cannot fit the verify budget, so it runs
	 * through the ADMA2 stack path qualified by B10. A setup failure is
	 * terminal: a silent PIO fallback would turn a working verdict into
	 * a budget exit. */
	if (dmaMode) {
		bool dmaOk = true;
		uint32_t dmaSkip = 0u;

		(void)runSmmuGate();
		if ((report.smmu_decision !=
		    GTA4L_EMMC_BLOCK_SMMU_DECISION_BYPASS) &&
		    (report.smmu_decision !=
		    GTA4L_EMMC_BLOCK_SMMU_DECISION_CB_OFF)) {
			dmaSkip = 1u;
			dmaOk = false;
		} else if (!dmaAllocate()) {
			dmaOk = false;
		} else if (!dmaCompare()) {
			dmaFails++;
			dmaOk = false;
		} else if (!runSmmuPostDma()) {
			dmaFails++;
			dmaOk = false;
		}
		if (dmaOk) {
			IOLockLock(gate);
			dmaEnabled = true;
			IOLockUnlock(gate);
			dmaActive = 1u;
			IOLockLock(reportLock);
			report.dma_cmp_pass = dmaCmpPass;
			report.dma_cmp_total = dmaCmpTotal;
			IOLockUnlock(reportLock);
		} else {
			IOLockLock(reportLock);
			report.dma = 1u;
			report.dma_mode =
			    GTA4L_EMMC_BLOCK_DMA_MODE_ADMA2_32;
			report.dma_smmu = report.smmu_decision;
			report.dma_cmp_pass = dmaCmpPass;
			report.dma_cmp_total = dmaCmpTotal;
			report.dma_fails = dmaFails;
			report.dma_skip = dmaSkip;
			IOLockUnlock(reportLock);
			reason = GTA4L_EMMC_BLOCK_WINDOWS_REASON_DMA;
			goto done;
		}
	}

	/* The block storage driver publishes the whole media and the GUID
	 * scheme publishes the partitions asynchronously after start. The
	 * S4 pre-write boot (2026-11-15) looked them up once here and
	 * reported reason=15 with reads=0, before the scheme had probed the
	 * GPT. Wait with the bulk rung's bounded discovery budget. */
	{
		uint32_t gptLineValue = 0u;

		if ((PE_parse_boot_argn("gta4l-emmc-gpt-line",
		    &gptLineValue, sizeof(gptLineValue)) != 0) &&
		    (gptLineValue == 1u)) {
			/* Discovery does not need the IOMedia stack: read the
			 * GPT directly so a unit whose storage driver has not
			 * published yet cannot stall this path. */
			bool found;

			char nt_line[512];

			IOLockLock(gate);
			found = discoverUserdata();
			IOLockUnlock(gate);
			(void)found;
			/* The Novatek probe runs here, before root mount: a boot
			 * with no published root would panic at IOKitBSDInit
			 * before the 60 s touch thread. */
			if (gta4l_novatek_probe_line(nt_line,
			    sizeof(nt_line)) != 0) {
				panic("%s", nt_line);
			}
			gptLineExit = true;
			partWaited = 0u;
			goto done;
		}
	}
	media = waitUserdataMedia(&count, &partWaited, &reason);
	windowsUserdata = media;
	IOLockLock(reportLock);
	report.windows_match_count = count;
	report.windows_partition_wait_ms = partWaited;
	IOLockUnlock(reportLock);
	if (gptLineExit) {
		goto done;
	}
	if ((media == nullptr) || (count != 1u)) {
		if (reason == GTA4L_EMMC_BLOCK_WINDOWS_REASON_NONE) {
			reason = GTA4L_EMMC_BLOCK_WINDOWS_REASON_MEDIA;
		}
		goto done;
	}
	if (!media->open(this, 0, kIOStorageAccessReader)) {
		reason = GTA4L_EMMC_BLOCK_WINDOWS_REASON_OPEN;
		goto done;
	}
	windowsUserdataOpen = true;
	windowsManifest = (uint8_t *)IOMallocAligned(
	    GTA4L_EMMC_BLOCK_WINDOWS_MANIFEST_BYTES, PAGE_SIZE);
	if (windowsManifest == nullptr) {
		reason = GTA4L_EMMC_BLOCK_WINDOWS_REASON_READ;
		goto done;
	}
	if (!windowsRead(media, 0, GTA4L_EMMC_BLOCK_WINDOWS_MANIFEST_BYTES,
	    windowsManifest)) {
		reason = GTA4L_EMMC_BLOCK_WINDOWS_REASON_READ;
		goto done;
	}
	(void)gta4l_emmc_block_windows_parse(windowsManifest,
	    GTA4L_EMMC_BLOCK_WINDOWS_MANIFEST_BYTES,
	    userdataBlocks * GTA4L_EMMC_BLOCK_BYTES, &parsed);
	IOLockLock(reportLock);
	report.windows_valid = parsed.valid;
	report.windows_reason = parsed.reason;
	report.windows_count = parsed.count;
	report.windows_image_bytes = parsed.image_bytes;
	memcpy(report.windows_manifest_digest, parsed.manifest_sha256,
	    sizeof(report.windows_manifest_digest));
	memcpy(report.windows_entry, parsed.window,
	    sizeof(report.windows_entry));
	IOLockUnlock(reportLock);
	if (parsed.valid == 0u) {
		goto done;
	}
	if (verifyMode && !runVerify(media, &parsed)) {
		/* An unverified window is never published. Clearing the
		 * verified state above also makes the consumer exports
		 * refuse the volume. */
		publishError = GTA4L_EMMC_BLOCK_WINDOWS_PUBLISH_VERIFY;
		goto publish_done;
	}

	windowsReadStart = gta4l_emmc_platform_counter();
	windowsReadStarted = true;
	windowsReadChunks = 0u;
	windowsChunk = (uint8_t *)IOMallocContiguous(
	    GTA4L_EMMC_BLOCK_WINDOWS_CHUNK_BYTES, PAGE_SIZE, nullptr);
	if (windowsChunk == nullptr) {
		reason = GTA4L_EMMC_BLOCK_WINDOWS_REASON_READ;
		goto done;
	}
	for (index = 0; index < parsed.count; index++) {
		offset = parsed.window[index].offset;
		length = parsed.window[index].size;
		if (length < GTA4L_EMMC_BLOCK_WINDOWS_HEADER_BYTES) {
			reason = GTA4L_EMMC_BLOCK_WINDOWS_REASON_READ;
			goto done;
		}
		if (!windowsHashEdge(media, offset, digests[index][0],
		    &reason)) {
			goto done;
		}
		if (!windowsHashEdge(media,
		    offset + length - GTA4L_EMMC_BLOCK_WINDOWS_HEADER_BYTES,
		    digests[index][1], &reason)) {
			goto done;
		}
	}
	for (index = 0; index < parsed.count; index++) {
		if (strcmp(parsed.window[index].name, "OS") == 0) {
			osIndex = index;
			break;
		}
	}
	if (osIndex < parsed.count) {
		if (!windowsRead(media, parsed.window[osIndex].offset,
		    GTA4L_EMMC_BLOCK_WINDOWS_CHUNK_BYTES, windowsChunk)) {
			apfs = 0u;
		} else {
			windowsReadChunks++;
			apfs = gta4l_windows_apfs(windowsChunk,
			    GTA4L_EMMC_BLOCK_WINDOWS_CHUNK_BYTES, container);
		}
	}
	IOLockLock(reportLock);
	report.windows_apfs = apfs;
	memcpy(report.windows_header_digest, digests, sizeof(digests));
	memcpy(report.windows_container_uuid, container,
	    sizeof(report.windows_container_uuid));
	IOLockUnlock(reportLock);

	/* Capture the pure window-read time before any publication wait;
	 * `rms` must not grow with a media timeout. Early read failures
	 * still sample it at the done label below. */
	readTimed = windowsReadStarted;
	if (readTimed) {
		IOLockLock(reportLock);
		report.windows_read_ms =
		    (uint32_t)windowsElapsedMs();
		report.windows_read_chunks = windowsReadChunks;
		IOLockUnlock(reportLock);
	}

	phase = GTA4L_EMMC_BLOCK_WINDOWS_PHASE_PLAN;
	if (gta4l_emmc_block_windows_plan(&parsed, order,
	    &planCount) == 0u) {
		publishError = GTA4L_EMMC_BLOCK_WINDOWS_PUBLISH_PLAN;
		goto publish_done;
	}
	phase = GTA4L_EMMC_BLOCK_WINDOWS_PHASE_PREPARE;
	for (index = 0; index < planCount; index++) {
		uint32_t slot = order[index];

		pending[slot] = OSTypeAlloc(Gta4lEmmcBlock);
		if ((pending[slot] == nullptr) ||
		    !pending[slot]->init(nullptr) ||
		    !pending[slot]->configureWindow(this,
		    parsed.window[slot].name,
		    userdataFirstLba * GTA4L_EMMC_BLOCK_BYTES +
		    parsed.window[slot].offset,
		    parsed.window[slot].size) ||
		    !pending[slot]->attach(this)) {
			failSlot = slot;
			failDiag = 0u;
			mediaPolls = 0u;
			mediaWaitMs = 0u;
			publishError =
			    GTA4L_EMMC_BLOCK_WINDOWS_PUBLISH_PREPARE;
			goto publish_fail;
		}
		attached[slot] = true;
	}
	phase = GTA4L_EMMC_BLOCK_WINDOWS_PHASE_START;
	for (index = 0; index < planCount; index++) {
		uint32_t slot = order[index];

		if (!pending[slot]->start(this)) {
			failSlot = slot;
			failDiag = 0u;
			mediaPolls = 0u;
			mediaWaitMs = 0u;
			publishError =
			    GTA4L_EMMC_BLOCK_WINDOWS_PUBLISH_START;
			goto publish_fail;
		}
		started[slot] = true;
		published++;
		phase = GTA4L_EMMC_BLOCK_WINDOWS_PHASE_MEDIA;
		{
			uint32_t diag = 0u;
			uint32_t polls = 0u;
			uint32_t elapsed = 0u;
			uint8_t foundUuid[GTA4L_EMMC_BLOCK_WINDOWS_UUID_BYTES];

			bzero(foundUuid, sizeof(foundUuid));
			if (!waitWindowMedia(pending[slot], foundUuid,
			    GTA4L_EMMC_BLOCK_WINDOWS_MEDIA_WAIT_MS,
			    &diag, &polls, &elapsed)) {
				failSlot = slot;
				failDiag = diag;
				mediaPolls = polls;
				mediaWaitMs = elapsed;
				publishError =
				    GTA4L_EMMC_BLOCK_WINDOWS_PUBLISH_MEDIA;
				goto publish_fail;
			}
			if (strcmp(parsed.window[slot].name, "OS") == 0) {
				memcpy(volumeUuid, foundUuid,
				    sizeof(volumeUuid));
				volumeUuidValid = true;
			} else if (strcmp(parsed.window[slot].name,
			    "SystemOS") == 0) {
				memcpy(systemVolumeUuid, foundUuid,
				    sizeof(systemVolumeUuid));
				systemVolumeUuidValid = true;
			}
			mediaPolls = polls;
			mediaWaitMs = elapsed;
			mediaDiag |= diag;
		}
		mediaFound[slot] = 1u;
		phase = (index + 1u < planCount) ?
		    GTA4L_EMMC_BLOCK_WINDOWS_PHASE_START :
		    GTA4L_EMMC_BLOCK_WINDOWS_PHASE_COMPLETE;
	}
	goto publish_done;

publish_fail:
publish_done:
	for (index = planCount; index > 0u; index--) {
		uint32_t slot = order[index - 1u];

		if (started[slot]) {
			continue;
		}
		if (pending[slot] != nullptr) {
			if (attached[slot]) {
				pending[slot]->detach(this);
			}
			pending[slot]->release();
			pending[slot] = nullptr;
		}
	}
	if (publishError == GTA4L_EMMC_BLOCK_WINDOWS_PUBLISH_NONE) {
		failSlot = 0xffffffffu;
		failDiag = mediaDiag;
	}
	IOLockLock(reportLock);
	report.windows_phase = phase;
	report.windows_published = published;
	report.windows_publish_error = publishError;
	report.windows_fail_slot = failSlot;
	report.windows_fail_diag = failDiag;
	report.windows_media_polls = mediaPolls;
	report.windows_media_wait_ms = mediaWaitMs;
	report.windows_dma = dmaActive;
	memcpy(report.windows_media, mediaFound,
	    sizeof(report.windows_media));
	if (volumeUuidValid) {
		memcpy(report.windows_volume_uuid, volumeUuid,
		    sizeof(report.windows_volume_uuid));
	} else {
		bzero(report.windows_volume_uuid,
		    sizeof(report.windows_volume_uuid));
	}
	if (systemVolumeUuidValid) {
		memcpy(report.windows_system_volume_uuid, systemVolumeUuid,
		    sizeof(report.windows_system_volume_uuid));
	} else {
		bzero(report.windows_system_volume_uuid,
		    sizeof(report.windows_system_volume_uuid));
	}
	IOLockUnlock(reportLock);

done:
	if (windowsReadStarted && !readTimed) {
		IOLockLock(reportLock);
		report.windows_read_ms =
		    (uint32_t)windowsElapsedMs();
		report.windows_read_chunks = windowsReadChunks;
		IOLockUnlock(reportLock);
	}
	windowsReadStarted = false;
	if (dmaMode && (dmaActive == 0u)) {
		dmaRelease();
	}
	if (reason != GTA4L_EMMC_BLOCK_WINDOWS_REASON_NONE) {
		IOLockLock(reportLock);
		report.windows_valid = 0u;
		report.windows_reason = (uint32_t)reason;
		IOLockUnlock(reportLock);
	}
	if (windowsManifest != nullptr) {
		IOFreeAligned(windowsManifest,
		    GTA4L_EMMC_BLOCK_WINDOWS_MANIFEST_BYTES);
		windowsManifest = nullptr;
	}
	if (windowsChunk != nullptr) {
		IOFreeContiguous(windowsChunk,
		    GTA4L_EMMC_BLOCK_WINDOWS_CHUNK_BYTES);
		windowsChunk = nullptr;
	}
	if (windowsUserdataOpen && (windowsUserdata != nullptr)) {
		windowsUserdata->close(this, 0);
		windowsUserdataOpen = false;
	}
	if (windowsUserdata != nullptr) {
		windowsUserdata->release();
		windowsUserdata = nullptr;
	}
#if GTA4L_EMMC_BLOCK_VERIFY_BUILT
	if (vreadMode &&
	    (reason == GTA4L_EMMC_BLOCK_WINDOWS_REASON_NONE) &&
	    (publishError == GTA4L_EMMC_BLOCK_WINDOWS_PUBLISH_NONE) &&
	    (published == 2u)) {
		(void)runVread(pending, &parsed);
	}
#endif
	if (rootMode && (reason == GTA4L_EMMC_BLOCK_WINDOWS_REASON_NONE) &&
	    (publishError == GTA4L_EMMC_BLOCK_WINDOWS_PUBLISH_NONE)) {
		/* Lifetime mode: the verified windows stay online and the boot
		 * continues. The terminal panic is reserved for a failure
		 * before root mount. */
		IOLockLock(reportLock);
		reportDone = true;
		rootPublishedTicks = gta4l_emmc_platform_counter();
		IOLog("GTA4L-EMMC P5 ROOT: online=1 windows=%u verify=%u "
		    "dma=%u\n", published, report.verify_valid,
		    report.windows_dma);
		IOLockUnlock(reportLock);
#if defined(XNU_OWNER_ROOT_AUDIT) && XNU_OWNER_ROOT_AUDIT
		gta4l_root_summary_owner = this;
#endif
#if defined(XNU_NATIVE_RAM_BLOCK) && XNU_NATIVE_RAM_BLOCK
		gta4l_store_owner = this;
		__atomic_store_n(&g_store_owner_us, gta4l_stats_now_us(),
		    __ATOMIC_RELAXED);
#endif
		/* The owner also serves the vendor reader, so it is published
		 * even when there is no container; a reader checks
		 * fwHeaderValid before it uses the container path. */
		(void)touchFirmwareLoad();
		__atomic_store_n(&gta4l_touchfw_owner, this, __ATOMIC_RELEASE);
		(void)logStart();
		return false;
	}
	if (gptLineExit) {
		/* A clean exit must also stand the 30 s watchdog down, or it
		 * fires before a later diagnostic can report. */
		IOLockLock(reportLock);
		reportDone = true;
		IOLockUnlock(reportLock);
		return false;
	}
	panicWithReport();
	return false;
}

#if GTA4L_EMMC_BLOCK_VERIFY_BUILT
struct gta4l_verified_window_state {
	const char *label;
	const char *uuid_text;
	const uint8_t *header;
	const uint8_t *signature;
	uint8_t *envelope;
	uint8_t manifest_sha384[48];
	uint32_t table_bytes;
	uint32_t blocks;
	uint64_t image_bytes;
	struct vr_view view;
	uint32_t ready;
};

static struct gta4l_verified_window_state gta4l_verified_window[2];
static bool gta4l_root_mount_seen;

#if defined(XNU_OWNER_ROOT_AUDIT) && XNU_OWNER_ROOT_AUDIT
void
Gta4lEmmcBlock::rootSummary(char *buffer, size_t size) const
{
	bool locked = false;

	if ((buffer == nullptr) || (size == 0u)) {
		return;
	}
	if (reportLock != nullptr) {
		locked = IOLockTryLock(reportLock);
	}
	if (!locked) {
		snprintf(buffer, size, "drv=busy");
		return;
	}
#if defined(XNU_NATIVE_RAM_BLOCK) && XNU_NATIVE_RAM_BLOCK
	snprintf(buffer, size,
	    "drv=online=%u win=%u errors=%u recov=%u offline=%u mount=%u "
	    "st=%u cc=%u why=%s oc=%u sm=%u ps=%u", online ? 1u : 0u,
	    report.windows_published, rootErrors, rootRecoveries,
	    rootOfflineNotified ? 1u : 0u,
	    gta4l_root_mount_seen ? 1u : 0u, storeArmed,
	    (storeArmed != 0u) ? storeCacheCtrl : 0u, g_store_why,
	    g_store_open_calls,
	    (g_store_open_mode <= 3u) ? g_store_open_mode : 9u,
	    (unsigned)__atomic_load_n(&native_data_persist_state,
	    __ATOMIC_RELAXED));
#else
	snprintf(buffer, size,
	    "drv=online=%u win=%u errors=%u recov=%u offline=%u mount=%u "
	    "st=%u cc=%u", online ? 1u : 0u, report.windows_published,
	    rootErrors, rootRecoveries, rootOfflineNotified ? 1u : 0u,
	    gta4l_root_mount_seen ? 1u : 0u, storeArmed,
	    (storeArmed != 0u) ? storeCacheCtrl : 0u);
#endif
	IOLockUnlock(reportLock);
}

void
Gta4lEmmcBlock::speedSummary(uint64_t out[6]) const
{
	bool locked = false;

	if (out == 0) {
		return;
	}
	out[0] = 0;
	out[1] = 0;
	out[2] = 0;
	out[3] = 0;
	out[4] = 0;
	out[5] = 0;
	if (reportLock != nullptr) {
		locked = IOLockTryLock(reportLock);
	}
	if (!locked) {
		return;
	}
	out[0] = report.speed_wtry;
	out[1] = report.speed_wid;
	out[2] = report.speed_wfall;
	out[3] = report.speed_verified;
	out[4] = report.speed_hb;
	out[5] = report.speed_ha;
	IOLockUnlock(reportLock);
}

extern "C" void
native_gta4l_emmc_speed(uint64_t out[6])
{
	Gta4lEmmcBlock *owner = gta4l_root_summary_owner;

	if (out == 0) {
		return;
	}
	out[0] = 0;
	out[1] = 0;
	out[2] = 0;
	out[3] = 0;
	out[4] = 0;
	out[5] = 0;
	if (owner != nullptr) {
		owner->speedSummary(out);
	}
}

extern "C" void
native_owner_root_summary(char *buffer, size_t size)
{
	Gta4lEmmcBlock *owner = gta4l_root_summary_owner;

	if ((buffer == nullptr) || (size == 0u)) {
		return;
	}
	if (owner == nullptr) {
		snprintf(buffer, size, "drv=none");
		return;
	}
	owner->rootSummary(buffer, size);
}
#endif

#endif /* GTA4L_EMMC_BLOCK_VERIFY_BUILT */

#if !defined(XNU_NATIVE_RAM_BLOCK) || !XNU_NATIVE_RAM_BLOCK
extern "C" int
native_ram_block_gpu_addon(const uint8_t **addon, uint64_t *bytes)
{
	(void)addon;
	(void)bytes;
	return 0;
}

/* The log window uses the store's qualified 4 KiB write path, so a build
 * without RamBlock keeps the boot argument inert. */
int
Gta4lEmmcBlock::logStart(void)
{
	return 0;
}

void
Gta4lEmmcBlock::logFlushNow(bool wait)
{
	(void)wait;
}

void
Gta4lEmmcBlock::logStopNow(void)
{
	(void)gta4l_log_owner;
}

extern "C" void
gta4l_log_flush_now(void)
{
}

#else
/* The board's persistent Data store: one bounded window inside userdata,
 * owned by the RamBlock overlay and opened only by gta4l-data-persist.
 * Mode 1 proves the window read-only; mode 2 initializes a blank window;
 * mode 3 resumes only an overlay whose header matches this exact seed.
 * RamBlock still sees 2 for both write policies. */
extern uint8_t native_ram_block_seed_sha256[32];

unsigned
Gta4lEmmcBlock::storeMode(void)
{
	uint32_t value = 0;

	if (storeModeValue >= 0) {
		return (unsigned)storeModeValue;
	}
	if (!PE_parse_boot_argn("gta4l-data-persist", &value,
	    sizeof(value)) || (value > 3u)) {
		value = 0u;
	}
	storeModeValue = (int32_t)value;
	return (unsigned)value;
}

/* First CMD23+CMD25 qualification: read the 4 KiB slot back and compare it
 * before the commit record is written. Off by default; a failed compare
 * stops all writes, and the old slot stays the committed one. */
unsigned
Gta4lEmmcBlock::storeVerify(void)
{
	uint32_t value = 0;

	if (storeVerifyValue >= 0) {
		return (unsigned)storeVerifyValue;
	}
	if (!PE_parse_boot_argn("gta4l-store-verify", &value,
	    sizeof(value))) {
		value = 0u;
	}
	storeVerifyValue = (int32_t)(value != 0u);
	return (unsigned)storeVerifyValue;
}

int
Gta4lEmmcBlock::storeOpen(uint64_t blocks, uint64_t *firstLba,
    const char **why)
{
	struct gta4l_emmc_store_geometry geometry;
	uint8_t ext_csd[GTA4L_EMMC_EXT_CSD_BYTES];
	uint64_t pages;
	uint64_t image = 0u;
	uint32_t valid = 0u;
	uint32_t published = 0u;
	uint32_t reason = GTA4L_EMMC_STORE_OK;
	unsigned mode = storeMode();
	unsigned ramMode;
	uint64_t openBegin = gta4l_stats_now_us();
	int result;

	ramMode = (mode == 3u) ? 2u : mode;
	if (why != nullptr) {
		*why = "";
	}
	if (mode == 0u) {
		if (why != nullptr) {
			*why = "off";
		}
		return 0;
	}
	if ((firstLba == nullptr) || (blocks == 0u)) {
		if (why != nullptr) {
			*why = "argument";
		}
		return 0;
	}
	if (mode == 3u) {
		uint32_t reset = 0;

		/* Resume must never recreate the overlay. RamBlock's
		 * sheng-data-reset argument would turn a valid header into a
		 * fresh one, so refuse it in this mode. */
		if (PE_parse_boot_argn("sheng-data-reset", &reset,
		    sizeof(reset)) && ((reset == 1u) || (reset == 2u))) {
			if (why != nullptr) {
				*why = "reset not allowed";
			}
			return 0;
		}
	}
	if ((gate == nullptr) || !online || (capacityBlocks == 0u)) {
		if (why != nullptr) {
			*why = "no driver";
		}
		return 0;
	}
	IOLockLock(reportLock);
	valid = report.windows_valid;
	published = report.windows_published;
	image = report.windows_image_bytes;
	IOLockUnlock(reportLock);
	if ((valid == 0u) || (published != 2u) || (image == 0u)) {
		if (why != nullptr) {
			*why = "no verified layout";
		}
		return 0;
	}
	IOLockLock(gate);
	if (storeArmed != 0u) {
		result = (storeArmed == ramMode) ? 1 : 0;
		if (result != 0) {
			*firstLba = storePlan.first_lba;
		} else if (why != nullptr) {
			*why = "already open";
		}
		IOLockUnlock(gate);
		return result;
	}
	if (!storeVerifyGpt()) {
		if (why != nullptr) {
			*why = "gpt";
		}
		IOLockUnlock(gate);
		return 0;
	}
	result = gta4l_emmc_read_ext_csd(&host, ext_csd);
	if (result != GTA4L_EMMC_OK) {
		if (why != nullptr) {
			*why = "ext_csd";
		}
		IOLockUnlock(gate);
		return 0;
	}
	storeCacheCtrl = ext_csd[GTA4L_EMMC_EXT_CSD_CACHE_CTRL_OFF] & 1u;
	storeCacheSize = (uint32_t)ext_csd[249] |
	    ((uint32_t)ext_csd[250] << 8) |
	    ((uint32_t)ext_csd[251] << 16) |
	    ((uint32_t)ext_csd[252] << 24);
	g_store_hs_timing = ext_csd[GTA4L_EMMC_EXT_CSD_HS_TIMING_OFF];
	/* Byte 183 is write-only, so report the driver's verified mode. */
	g_store_bus_width = host.bus_width;
	g_store_ddr = ((gta4l_emmc_read_host_control2(&host) &
	    GTA4L_EMMC_HOST_CONTROL2_UHS_MASK) ==
	    GTA4L_EMMC_HOST_CONTROL2_UHS_DDR50) ? 1u : 0u;
	g_store_clock_hz = host.clock_hz;
	g_store_device_type = ext_csd[GTA4L_EMMC_EXT_CSD_DEVICE_TYPE_OFF];
	g_store_wr_rel_param = ext_csd[GTA4L_EMMC_EXT_CSD_WR_REL_PARAM_OFF];
	g_store_wr_rel_set = ext_csd[GTA4L_EMMC_EXT_CSD_WR_REL_SET_OFF];
	g_store_rel_wr_sec_c = ext_csd[GTA4L_EMMC_EXT_CSD_REL_WR_SEC_C_OFF];
	IOLog("GTA4L-EMMC STORE: ext_csd device_type=%u wr_rel_param=%u "
	    "wr_rel_set=%u rel_wr_sec_c=%u\n",
	    ext_csd[GTA4L_EMMC_EXT_CSD_DEVICE_TYPE_OFF],
	    ext_csd[GTA4L_EMMC_EXT_CSD_WR_REL_PARAM_OFF],
	    ext_csd[GTA4L_EMMC_EXT_CSD_WR_REL_SET_OFF],
	    ext_csd[GTA4L_EMMC_EXT_CSD_REL_WR_SEC_C_OFF]);
	if ((ramMode == 2u) && (storeCacheCtrl != 0u)) {
		if (why != nullptr) {
			*why = "cache enabled";
		}
		IOLockUnlock(gate);
		return 0;
	}
	if (gta4l_emmc_store_pages(blocks, &pages) == 0) {
		if (why != nullptr) {
			*why = "size";
		}
		IOLockUnlock(gate);
		return 0;
	}
	bzero(&geometry, sizeof(geometry));
	geometry.partition_first_lba = userdataFirstLba;
	geometry.partition_last_lba = userdataFirstLba + userdataBlocks - 1u;
	geometry.root_image_bytes = image;
	geometry.disk_bytes = pages * GTA4L_EMMC_STORE_BLOCK_BYTES;
	geometry.reserve_blocks = GTA4L_EMMC_STORE_RESERVE_BLOCKS;
	geometry.guard_blocks = GTA4L_EMMC_STORE_GUARD_BLOCKS;
	if (gta4l_emmc_store_plan_build(&geometry, &storePlan, &reason) == 0) {
		if (why != nullptr) {
			*why = gta4l_emmc_store_reason_string(reason);
		}
		IOLockUnlock(gate);
		return 0;
	}
	if (storePlan.blocks != blocks) {
		if (why != nullptr) {
			*why = "size";
		}
		IOLockUnlock(gate);
		return 0;
	}
	if (mode >= 2u) {
		uint8_t *header;
		uint32_t hindex;
		int headerState;

		header = (uint8_t *)IOMallocAligned(
		    GTA4L_EMMC_STORE_BLOCK_BYTES, PAGE_SIZE);
		if (header == nullptr) {
			if (why != nullptr) {
				*why = "header memory";
			}
			IOLockUnlock(gate);
			return 0;
		}
		for (hindex = 0u;
		    hindex < GTA4L_EMMC_STORE_SECTORS_PER_BLOCK; hindex++) {
			if (gta4l_emmc_read_block(&host,
			    storePlan.first_lba + hindex,
			    header + hindex * GTA4L_EMMC_STORE_SECTOR_BYTES) !=
			    GTA4L_EMMC_OK) {
				IOFreeAligned(header,
				    GTA4L_EMMC_STORE_BLOCK_BYTES);
				if (why != nullptr) {
					*why = "header read";
				}
				IOLockUnlock(gate);
				return 0;
			}
		}
		headerState = gta4l_emmc_store_header_state(header,
		    GTA4L_EMMC_STORE_BLOCK_BYTES, pages,
		    native_ram_block_seed_sha256);
		IOFreeAligned(header, GTA4L_EMMC_STORE_BLOCK_BYTES);
		if (!gta4l_emmc_store_mode_allows(mode, headerState)) {
			if (why != nullptr) {
				if (headerState ==
				    GTA4L_EMMC_STORE_HEADER_DAMAGED) {
					*why = "damaged metadata";
				} else if (headerState ==
				    GTA4L_EMMC_STORE_HEADER_OTHER_SEED) {
					*why = "other seed";
				} else if (headerState ==
				    GTA4L_EMMC_STORE_HEADER_FOREIGN) {
					*why = "foreign metadata";
				} else if (mode == 2u) {
					*why = "already initialized";
				} else {
					*why = "not initialized";
				}
			}
			IOLockUnlock(gate);
			return 0;
		}
	}
	storeArmed = ramMode;
	storeWriteFailed = false;
	storeMultiWrite = true;
	*firstLba = storePlan.first_lba;
	IOLog("GTA4L-EMMC STORE: mode=%u ram=%u open=1 blocks=%llu lba=%llu "
	    "cache=%u/%u\n", mode, ramMode, (unsigned long long)blocks,
	    (unsigned long long)storePlan.first_lba, storeCacheCtrl,
	    storeCacheSize);
	__atomic_store_n(&g_stats_open_us,
	    gta4l_stats_now_us() - openBegin, __ATOMIC_RELAXED);
	IOLockUnlock(gate);
	return 1;
}

int
Gta4lEmmcBlock::storeRead(uint64_t relativeBlock, uint32_t blocks,
    void *destination)
{
	uint64_t first = 0u;
	uint64_t last = 0u;
	uint32_t reason = GTA4L_EMMC_STORE_OK;
	uint32_t index;
	uint8_t *bytes = (uint8_t *)destination;

	if ((destination == nullptr) || (blocks == 0u) || (gate == nullptr)) {
		return 0;
	}
	gta4l_stats_add(&g_stats_sr_calls, 1u);
	gta4l_stats_add(&g_stats_sr_blocks, blocks);
	{
		uint64_t t0 = gta4l_stats_now_us();
		uint64_t t1;

		IOLockLock(gate);
		t1 = gta4l_stats_now_us();
		gta4l_stats_add(&g_stats_gate_wait_us, t1 - t0);
		if ((storeArmed == 0u) ||
		    (gta4l_emmc_store_extent(&storePlan, relativeBlock, blocks,
		    storeArmed, &first, &last, &reason) == 0)) {
			gta4l_stats_hold(t1);
			IOLockUnlock(gate);
			return 0;
		}
		gta4l_stats_hold(t1);
		IOLockUnlock(gate);
	}
	for (index = 0u; index < blocks; ) {
		/* One CMD18 for up to eight 4 KiB blocks (32 KiB). The previous
		 * path issued eight CMD17 per block, so the 6 GiB record-area
		 * open alone paid 98,304 single-block reads. The gate is still
		 * released between batches so verified-root reads interleave. */
		const uint32_t kBatchBlocks = 8u;
		struct gta4l_emmc_multi_result multi;
		uint64_t t0 = gta4l_stats_now_us();
		uint64_t t1;
		uint32_t batch = blocks - index;
		uint32_t sectors;
		int rc;

		if (batch > kBatchBlocks) {
			batch = kBatchBlocks;
		}
		sectors = batch * GTA4L_EMMC_STORE_SECTORS_PER_BLOCK;
		IOLockLock(gate);
		t1 = gta4l_stats_now_us();
		gta4l_stats_add(&g_stats_gate_wait_us, t1 - t0);
		if (storeArmed == 0u) {
			gta4l_stats_hold(t1);
			IOLockUnlock(gate);
			return 0;
		}
		rc = gta4l_emmc_read_multi_result(&host,
		    first + (uint64_t)index *
		    GTA4L_EMMC_STORE_SECTORS_PER_BLOCK, sectors,
		    bytes + (uint64_t)index * GTA4L_EMMC_STORE_BLOCK_BYTES,
		    &multi);
		gta4l_stats_hold(t1);
		IOLockUnlock(gate);
		if ((rc != GTA4L_EMMC_OK) ||
		    (multi.transport_result != GTA4L_EMMC_OK) ||
		    (multi.requested_blocks != sectors) ||
		    (multi.completed_blocks != sectors) ||
		    (multi.stop_attempted == 0u) ||
		    (multi.stop_result != 0)) {
			return 0;
		}
		index += batch;
	}
	return 1;
}

int
Gta4lEmmcBlock::storeWriteMulti(uint32_t lba, const void *source)
{
	struct gta4l_emmc_adma_result result;
	uint32_t entries;
	int rc;

	if (!dmaMode) {
		return gta4l_emmc_write_blocks(&host, lba,
		    GTA4L_EMMC_STORE_SECTORS_PER_BLOCK, source);
	}
	gta4l_stats_add(&g_stats_adma_writes, 1u);
	if ((dmaTable == nullptr) || (dmaBuffer == nullptr) ||
	    (dmaBufferDescriptor == nullptr) ||
	    (dmaTableDescriptor == nullptr)) {
		gta4l_stats_add(&g_stats_adma_write_fails, 1u);
		return GTA4L_EMMC_ERR_ARG;
	}
	/* SDR-only first qualification: copy the 4 KiB slot into the existing
	 * 32-bit bounce buffer, clean it and the descriptor table, then run
	 * CMD23+CMD25 with ADMA2. The caller holds the controller gate. */
	memcpy(dmaBuffer, source, GTA4L_EMMC_STORE_BLOCK_BYTES);
	entries = gta4l_emmc_block_adma_build(dmaTable,
	    GTA4L_EMMC_BLOCK_DMA_TABLE_BYTES, dmaBufferPhysical,
	    GTA4L_EMMC_STORE_BLOCK_BYTES,
	    GTA4L_EMMC_BLOCK_DMA_MAX_ENTRY_BYTES);
	if (entries == 0u) {
		gta4l_stats_add(&g_stats_adma_write_fails, 1u);
		return GTA4L_EMMC_ERR_ARG;
	}
	if (!dmaCacheStore(GTA4L_EMMC_STORE_BLOCK_BYTES)) {
		gta4l_stats_add(&g_stats_adma_write_fails, 1u);
		return GTA4L_EMMC_ERR_ARG;
	}
	rc = gta4l_emmc_write_blocks_adma(&host, lba,
	    GTA4L_EMMC_STORE_SECTORS_PER_BLOCK, dmaTablePhysical,
	    entries * 8u, &result);
	irqReport(false);
	if ((rc == GTA4L_EMMC_OK) &&
	    (result.completed_blocks != GTA4L_EMMC_STORE_SECTORS_PER_BLOCK)) {
		rc = GTA4L_EMMC_ERR_IO;
	}
	if (rc != GTA4L_EMMC_OK) {
		gta4l_stats_add(&g_stats_adma_write_fails, 1u);
	}
	return rc;
}

int
Gta4lEmmcBlock::storeWrite(uint64_t relativeBlock, uint32_t blocks,
    const void *source)
{
	uint64_t first = 0u;
	uint64_t last = 0u;
	uint64_t lba;
	uint32_t reason = GTA4L_EMMC_STORE_OK;
	uint32_t index;
	uint32_t sector;
	const uint8_t *bytes = (const uint8_t *)source;

	if ((source == nullptr) || (blocks == 0u) || (gate == nullptr)) {
		return 0;
	}
	gta4l_stats_add(&g_stats_sw_calls, 1u);
	gta4l_stats_add(&g_stats_sw_blocks, blocks);
	{
		uint64_t t0 = gta4l_stats_now_us();
		uint64_t t1;

		IOLockLock(gate);
		t1 = gta4l_stats_now_us();
		gta4l_stats_add(&g_stats_gate_wait_us, t1 - t0);
		if ((storeArmed != 2u) || storeWriteFailed ||
		    (__atomic_load_n(&g_store_panic_latched, __ATOMIC_ACQUIRE) != 0u) ||
		    (gta4l_emmc_store_extent(&storePlan, relativeBlock, blocks,
		    storeArmed, &first, &last, &reason) == 0)) {
			gta4l_stats_hold(t1);
			IOLockUnlock(gate);
			return 0;
		}
		gta4l_stats_hold(t1);
		IOLockUnlock(gate);
	}
	for (index = 0u; index < blocks; index++) {
		/* One block under the gate, then let a verified-root read in.
		 * The extent is fixed for the boot, so only the closed latch can
		 * change here; RamBlock releases its own lock between page
		 * commits, so store calls from two Data requests can interleave. */
		uint64_t t0 = gta4l_stats_now_us();
		uint64_t t1;
		uint64_t blockLba;
		int rc;

		IOLockLock(gate);
		t1 = gta4l_stats_now_us();
		gta4l_stats_add(&g_stats_gate_wait_us, t1 - t0);
		if ((storeArmed != 2u) || storeWriteFailed ||
		    (__atomic_load_n(&g_store_panic_latched, __ATOMIC_ACQUIRE) != 0u)) {
			gta4l_stats_hold(t1);
			IOLockUnlock(gate);
			return 0;
		}
		blockLba = first + (uint64_t)index *
		    GTA4L_EMMC_STORE_SECTORS_PER_BLOCK;
		if (blockLba > 0xFFFFFFFFull) {
			storeWriteFailed = true;
			IOLog("GTA4L-EMMC STORE: media write failed at "
			    "lba %llu; writes disabled\n",
			    (unsigned long long)blockLba);
			gta4l_stats_hold(t1);
			IOLockUnlock(gate);
			return 0;
		}
		if (gta4l_emmc_store_sector(&storePlan, blockLba,
		    GTA4L_EMMC_STORE_SECTORS_PER_BLOCK, storeArmed,
		    &reason) == 0) {
			storeWriteFailed = true;
			IOLog("GTA4L-EMMC STORE: sector bound failed at "
			    "lba %llu; writes disabled\n",
			    (unsigned long long)blockLba);
			gta4l_stats_hold(t1);
			IOLockUnlock(gate);
			return 0;
		}
		if (storeMultiWrite) {
			/* One CMD23 + CMD25 for the whole 4 KiB slot instead of
			 * eight CMD24s. Record sectors stay single-sector. */
			uint64_t w0 = gta4l_stats_now_us();
			uint64_t w1;

			rc = storeWriteMulti((uint32_t)blockLba,
			    bytes + (uint64_t)index *
			    GTA4L_EMMC_STORE_BLOCK_BYTES);
			w1 = gta4l_stats_now_us();
			if (rc == GTA4L_EMMC_ERR_NO_CMD23) {
				/* The card refused SET_BLOCK_COUNT and no data
				 * was sent; retry this slot with CMD24. */
				storeMultiWrite = false;
				IOLog("GTA4L-EMMC STORE: CMD23 refused; "
				    "using CMD24\n");
			} else if (rc != GTA4L_EMMC_OK) {
				storeWriteFailed = true;
				IOLog("GTA4L-EMMC STORE: multi-block write "
				    "failed at lba %llu; writes disabled\n",
				    (unsigned long long)blockLba);
				gta4l_stats_hold(t1);
				IOLockUnlock(gate);
				return 0;
			} else {
				if (storeVerify() != 0u) {
					uint8_t check[
					    GTA4L_EMMC_STORE_SECTOR_BYTES];
					int verifyError = 0;

					/* Qualify CMD25 before its record can be
					 * committed: a failed or misplaced slot
					 * must keep the old committed slot. */
					for (sector = 0u;
					    sector <
					    GTA4L_EMMC_STORE_SECTORS_PER_BLOCK;
					    sector++) {
						rc = gta4l_emmc_read_block(&host,
						    blockLba + sector, check);
						if ((rc != GTA4L_EMMC_OK) ||
						    (memcmp(check,
						    bytes + (uint64_t)index *
						    GTA4L_EMMC_STORE_BLOCK_BYTES +
						    sector *
						    GTA4L_EMMC_STORE_SECTOR_BYTES,
						    GTA4L_EMMC_STORE_SECTOR_BYTES)
						    != 0)) {
							verifyError = 1;
							break;
						}
					}
					if (verifyError != 0) {
						storeWriteFailed = true;
						IOLog("GTA4L-EMMC STORE: "
						    "multi-block verify failed at "
						    "lba %llu; writes disabled\n",
						    (unsigned long long)
						    blockLba);
						gta4l_stats_hold(t1);
						IOLockUnlock(gate);
						return 0;
					}
				}
				gta4l_stats_add(&g_stats_c24_count, 1u);
				gta4l_stats_add(&g_stats_c24_us, w1 - w0);
				gta4l_stats_max(&g_stats_c24_max_us,
				    w1 - w0);
				gta4l_stats_hold(t1);
				IOLockUnlock(gate);
				continue;
			}
		}
		for (sector = 0u;
		    sector < GTA4L_EMMC_STORE_SECTORS_PER_BLOCK; sector++) {
			uint64_t w0;
			uint64_t w1;

			lba = blockLba + sector;
			w0 = gta4l_stats_now_us();
			rc = gta4l_emmc_write_sector(&host, (uint32_t)lba,
			    bytes + (uint64_t)index *
			    GTA4L_EMMC_STORE_BLOCK_BYTES +
			    sector * GTA4L_EMMC_STORE_SECTOR_BYTES);
			w1 = gta4l_stats_now_us();
			gta4l_stats_add(&g_stats_c24_count, 1u);
			gta4l_stats_add(&g_stats_c24_us, w1 - w0);
			gta4l_stats_max(&g_stats_c24_max_us, w1 - w0);
			if (rc != GTA4L_EMMC_OK) {
				storeWriteFailed = true;
				IOLog("GTA4L-EMMC STORE: media write failed at "
				    "lba %llu; writes disabled\n",
				    (unsigned long long)lba);
				gta4l_stats_hold(t1);
				IOLockUnlock(gate);
				return 0;
			}
		}
		gta4l_stats_hold(t1);
		IOLockUnlock(gate);
	}
	return 1;
}

int
Gta4lEmmcBlock::storeWriteSector(uint64_t relativeBlock, uint32_t sector,
    const void *source)
{
	uint64_t first = 0u;
	uint64_t last = 0u;
	uint64_t lba;
	uint32_t reason = GTA4L_EMMC_STORE_OK;
	uint64_t t0;
	uint64_t t1;
	uint64_t w0;
	uint64_t w1;
	int rc;

	if ((source == nullptr) ||
	    (sector >= GTA4L_EMMC_STORE_SECTORS_PER_BLOCK) ||
	    (gate == nullptr)) {
		return 0;
	}
	gta4l_stats_add(&g_stats_sw_calls, 1u);
	t0 = gta4l_stats_now_us();
	IOLockLock(gate);
	t1 = gta4l_stats_now_us();
	gta4l_stats_add(&g_stats_gate_wait_us, t1 - t0);
	if ((storeArmed != 2u) || storeWriteFailed ||
	    (__atomic_load_n(&g_store_panic_latched, __ATOMIC_ACQUIRE) != 0u) ||
	    (gta4l_emmc_store_extent(&storePlan, relativeBlock, 1u,
	    storeArmed, &first, &last, &reason) == 0)) {
		gta4l_stats_hold(t1);
		IOLockUnlock(gate);
		return 0;
	}
	lba = first + sector;
	/* Second bound check, immediately before the media command. */
	if ((lba > 0xFFFFFFFFull) ||
	    (gta4l_emmc_store_sector(&storePlan, lba, 1u, storeArmed,
	    &reason) == 0)) {
		gta4l_stats_hold(t1);
		IOLockUnlock(gate);
		return 0;
	}
	w0 = gta4l_stats_now_us();
	rc = gta4l_emmc_write_sector(&host, (uint32_t)lba,
	    source);
	w1 = gta4l_stats_now_us();
	gta4l_stats_add(&g_stats_c24_count, 1u);
	gta4l_stats_add(&g_stats_c24_us, w1 - w0);
	gta4l_stats_max(&g_stats_c24_max_us, w1 - w0);
	if (rc != GTA4L_EMMC_OK) {
		storeWriteFailed = true;
		IOLog("GTA4L-EMMC STORE: media write failed at lba %llu; "
		    "writes disabled\n", (unsigned long long)lba);
		gta4l_stats_hold(t1);
		IOLockUnlock(gate);
		return 0;
	}
	gta4l_stats_add(&g_stats_record_writes, 1u);
	gta4l_stats_hold(t1);
	IOLockUnlock(gate);
	return 1;
}

int
Gta4lEmmcBlock::storeSync(void)
{
	return ((storeArmed == 2u) && !storeWriteFailed) ? 1 : 0;
}

bool
Gta4lEmmcBlock::storeVerifyGpt(void)
{
	return discoverUserdata();
}

/* --- Touch firmware in the reserve (Gta4lTouchFirmware.h) ---
 *
 * The installer copies the tablet's own vendor blobs here, so the boot image
 * carries no firmware. The window starts where the Data store ends, inside
 * the 1024 MiB reserve and far below the log window; both plans come from the
 * same verified userdata bounds. Nothing writes this region at boot. */

bool
Gta4lEmmcBlock::firmwareRead(uint64_t firstLba, uint32_t blocks,
    void *destination)
{
	uint8_t *bytes = (uint8_t *)destination;
	uint32_t index;

	if ((destination == nullptr) || (blocks == 0u) || (gate == nullptr)) {
		return false;
	}
	for (index = 0u; index < blocks; ) {
		const uint32_t kBatchBlocks = 8u;
		struct gta4l_emmc_multi_result multi;
		uint32_t batch = blocks - index;
		uint32_t sectors;
		int rc;

		if (batch > kBatchBlocks) {
			batch = kBatchBlocks;
		}
		sectors = batch * GTA4L_TOUCH_FW_SECTORS_PER_BLOCK;
		IOLockLock(gate);
		rc = gta4l_emmc_read_multi_result(&host,
		    firstLba + (uint64_t)index *
		    GTA4L_TOUCH_FW_SECTORS_PER_BLOCK, sectors,
		    bytes + (uint64_t)index * GTA4L_TOUCH_FW_BLOCK_BYTES,
		    &multi);
		IOLockUnlock(gate);
		if ((rc != GTA4L_EMMC_OK) ||
		    (multi.transport_result != GTA4L_EMMC_OK) ||
		    (multi.requested_blocks != sectors) ||
		    (multi.completed_blocks != sectors) ||
		    (multi.stop_attempted == 0u) ||
		    (multi.stop_result != 0)) {
			return false;
		}
		index += batch;
	}
	return true;
}

bool
Gta4lEmmcBlock::touchFirmwareLoad(void)
{
	struct gta4l_touch_fw_geometry geometry;
	struct gta4l_touch_fw_header header;
	uint8_t *block;
	uint32_t reason = GTA4L_TOUCH_FW_OK;
	uint32_t index;

	if (!userdataValid || (userdataBlocks == 0u)) {
		return false;
	}
	bzero(&geometry, sizeof(geometry));
	geometry.partition_first_lba = userdataFirstLba;
	geometry.partition_last_lba = userdataFirstLba + userdataBlocks - 1u;
	geometry.reserve_blocks = GTA4L_EMMC_STORE_RESERVE_BLOCKS;
	if (gta4l_touch_fw_plan_build(&geometry, &fwPlan, &reason) == 0) {
		IOLog("GTA4L-TOUCHFW: no window: %s\n",
		    gta4l_touch_fw_reason_string(reason));
		return false;
	}
	block = (uint8_t *)IOMallocAligned(GTA4L_TOUCH_FW_BLOCK_BYTES,
	    PAGE_SIZE);
	if (block == nullptr) {
		return false;
	}
	/* The verified-root and store readers can already be on the
	 * controller here, so this read goes through the same gate. */
	if (!firmwareRead(fwPlan.first_lba, 1u, block)) {
		IOLog("GTA4L-TOUCHFW: header read failed at lba %llu\n",
		    (unsigned long long)fwPlan.first_lba);
		IOFreeAligned(block, GTA4L_TOUCH_FW_BLOCK_BYTES);
		return false;
	}
	if (gta4l_touch_fw_header_parse(block, GTA4L_TOUCH_FW_BLOCK_BYTES,
	    &header, &reason) == 0) {
		/* A blank window is the normal state before the installer runs. */
		IOLog("GTA4L-TOUCHFW: no container (%s) lba=%llu\n",
		    gta4l_touch_fw_reason_string(reason),
		    (unsigned long long)fwPlan.first_lba);
		IOFreeAligned(block, GTA4L_TOUCH_FW_BLOCK_BYTES);
		return false;
	}
	if (fwHeaderBlock != nullptr) {
		IOFreeAligned(fwHeaderBlock, GTA4L_TOUCH_FW_BLOCK_BYTES);
	}
	fwHeaderBlock = block;
	fwHeader = header;
	fwHeaderValid = true;
	IOLog("GTA4L-TOUCHFW: entries=%u panel=%s lba=%llu used=%u\n",
	    header.entries, header.panel,
	    (unsigned long long)fwPlan.first_lba, header.used_bytes);
	return true;
}

static int
gta4l_vendor_io_read(void *context, uint64_t firstSector, uint32_t sectors,
    void *destination)
{
	Gta4lEmmcBlock *owner = (Gta4lEmmcBlock *)context;

	if ((owner == nullptr) ||
	    ((firstSector % GTA4L_TOUCH_FW_SECTORS_PER_BLOCK) != 0u) ||
	    (sectors == 0u) ||
	    ((sectors % GTA4L_TOUCH_FW_SECTORS_PER_BLOCK) != 0u)) {
		return 0;
	}
	return owner->firmwareRead(firstSector,
	    sectors / GTA4L_TOUCH_FW_SECTORS_PER_BLOCK, destination) ? 1 : 0;
}

int
Gta4lEmmcBlock::vendorFirmware(const char *name, const uint8_t **blob,
    uint32_t *bytes)
{
	struct gta4l_touch_vendor_io io;
	struct gta4l_touch_vendor_map vendor;
	struct gta4l_emmc_bulk_sha_ctx sha;
	uint8_t digest[32];
	uint8_t *scratch;
	uint8_t *buffer;
	uint32_t reason = GTA4L_TOUCH_VENDOR_OK;
	uint32_t got = 0u;

	if ((name == nullptr) || (blob == nullptr) || (bytes == nullptr) ||
	    !superValid) {
		return 0;
	}
	scratch = (uint8_t *)IOMallocAligned(GTA4L_TOUCH_FW_BLOCK_BYTES,
	    PAGE_SIZE);
	if (scratch == nullptr) {
		return 0;
	}
	if (!firmwareRead(superFirstLba +
	    GTA4L_TOUCH_VENDOR_LP_OFFSET / GTA4L_TOUCH_FW_SECTOR_BYTES,
	    1u, scratch)) {
		IOLog("GTA4L-TOUCHFW: vendor metadata read failed\n");
		IOFreeAligned(scratch, GTA4L_TOUCH_FW_BLOCK_BYTES);
		return 0;
	}
	if (!gta4l_touch_vendor_find_partition(scratch,
	    GTA4L_TOUCH_FW_BLOCK_BYTES, superFirstLba, superSectors,
	    "vendor", &vendor, &reason)) {
		IOLog("GTA4L-TOUCHFW: vendor partition: %s\n",
		    gta4l_touch_vendor_reason_string(reason));
		IOFreeAligned(scratch, GTA4L_TOUCH_FW_BLOCK_BYTES);
		return 0;
	}
	io.context = this;
	io.read = gta4l_vendor_io_read;
	io.block = scratch;
	io.block_bytes = GTA4L_TOUCH_FW_BLOCK_BYTES;
	buffer = (uint8_t *)IOMallocAligned(
	    GTA4L_TOUCH_VENDOR_EXT4_MAX_FILE_BYTES, PAGE_SIZE);
	if (buffer == nullptr) {
		IOFreeAligned(scratch, GTA4L_TOUCH_FW_BLOCK_BYTES);
		return 0;
	}
	if (!gta4l_touch_vendor_read_file(&io, &vendor, name, buffer,
	    GTA4L_TOUCH_VENDOR_EXT4_MAX_FILE_BYTES, &got, &reason)) {
		IOFreeAligned(buffer, GTA4L_TOUCH_VENDOR_EXT4_MAX_FILE_BYTES);
		IOFreeAligned(scratch, GTA4L_TOUCH_FW_BLOCK_BYTES);
		IOLog("GTA4L-TOUCHFW: vendor %s: %s\n", name,
		    gta4l_touch_vendor_reason_string(reason));
		return 0;
	}
	IOFreeAligned(scratch, GTA4L_TOUCH_FW_BLOCK_BYTES);
	gta4l_emmc_bulk_sha_init(&sha);
	gta4l_emmc_bulk_sha_update(&sha, buffer, got);
	gta4l_emmc_bulk_sha_final(&sha, digest);
	if (gta4l_touch_fw_hash_pinned(name, digest) == 0) {
		IOLog("GTA4L-TOUCHFW: %s from vendor: %s\n", name,
		    gta4l_touch_fw_reason_string(GTA4L_TOUCH_FW_UNPINNED));
		IOFreeAligned(buffer, GTA4L_TOUCH_VENDOR_EXT4_MAX_FILE_BYTES);
		return 0;
	}
	if (fwBlob != nullptr) {
		IOFreeAligned(fwBlob, fwBlobAllocBytes);
	}
	fwBlob = buffer;
	fwBlobBytes = got;
	fwBlobAllocBytes = GTA4L_TOUCH_VENDOR_EXT4_MAX_FILE_BYTES;
	*blob = fwBlob;
	*bytes = fwBlobBytes;
	IOLog("GTA4L-TOUCHFW: %s from vendor bytes=%u\n", name, got);
	return 1;
}

int
Gta4lEmmcBlock::touchFirmware(const char *name, const uint8_t **blob,
    uint32_t *bytes)
{
	struct gta4l_touch_fw_entry entry;
	struct gta4l_emmc_bulk_sha_ctx sha;
	uint8_t digest[32];
	uint8_t *buffer;
	uint32_t reason = GTA4L_TOUCH_FW_OK;

	if ((name == nullptr) || (blob == nullptr) || (bytes == nullptr)) {
		return 0;
	}
	/* The live vendor partition wins; the userdata container is the
	 * fallback for a tablet without a readable super. */
	if (vendorFirmware(name, blob, bytes) != 0) {
		return 1;
	}
	if (!fwHeaderValid || (fwHeaderBlock == nullptr)) {
		return 0;
	}
	if (gta4l_touch_fw_find(fwHeaderBlock, GTA4L_TOUCH_FW_BLOCK_BYTES,
	    name, &entry, &reason) == 0) {
		IOLog("GTA4L-TOUCHFW: %s: %s\n", name,
		    gta4l_touch_fw_reason_string(reason));
		return 0;
	}
	/* Only a blob this build has verified is allowed out of the window. */
	if (gta4l_touch_fw_hash_pinned(name, entry.sha256) == 0) {
		IOLog("GTA4L-TOUCHFW: %s: %s\n", name,
		    gta4l_touch_fw_reason_string(GTA4L_TOUCH_FW_UNPINNED));
		return 0;
	}
	buffer = (uint8_t *)IOMallocAligned(entry.bytes, PAGE_SIZE);
	if (buffer == nullptr) {
		return 0;
	}
	if (!firmwareRead(fwPlan.first_lba +
	    entry.offset / GTA4L_TOUCH_FW_SECTOR_BYTES,
	    entry.bytes / GTA4L_TOUCH_FW_BLOCK_BYTES, buffer)) {
		IOLog("GTA4L-TOUCHFW: %s: read failed\n", name);
		IOFreeAligned(buffer, entry.bytes);
		return 0;
	}
	gta4l_emmc_bulk_sha_init(&sha);
	gta4l_emmc_bulk_sha_update(&sha, buffer, entry.bytes);
	gta4l_emmc_bulk_sha_final(&sha, digest);
	if (memcmp(digest, entry.sha256, sizeof(digest)) != 0) {
		IOLog("GTA4L-TOUCHFW: %s: %s\n", name,
		    gta4l_touch_fw_reason_string(GTA4L_TOUCH_FW_HASH));
		IOFreeAligned(buffer, entry.bytes);
		return 0;
	}
	if (fwBlob != nullptr) {
		IOFreeAligned(fwBlob, fwBlobAllocBytes);
	}
	fwBlob = buffer;
	fwBlobBytes = entry.bytes;
	fwBlobAllocBytes = entry.bytes;
	*blob = fwBlob;
	*bytes = fwBlobBytes;
	IOLog("GTA4L-TOUCHFW: %s verified bytes=%u\n", name,
	    (unsigned)fwBlobBytes);
	return 1;
}

int
Gta4lEmmcBlock::touchFirmwarePanel(char *out, size_t size)
{
	if ((out == nullptr) || (size == 0u) || !fwHeaderValid) {
		return 0;
	}
	snprintf(out, size, "%s", fwHeader.panel);
	return (out[0] != '\0') ? 1 : 0;
}

extern "C" int
gta4l_emmc_touch_firmware(const char *name, const uint8_t **blob,
    uint32_t *bytes)
{
	Gta4lEmmcBlock *owner =
	    __atomic_load_n(&gta4l_touchfw_owner, __ATOMIC_ACQUIRE);

	return (owner != nullptr) ?
	    owner->touchFirmware(name, blob, bytes) : 0;
}

extern "C" int
gta4l_emmc_touch_firmware_panel(char *out, size_t size)
{
	Gta4lEmmcBlock *owner =
	    __atomic_load_n(&gta4l_touchfw_owner, __ATOMIC_ACQUIRE);

	return (owner != nullptr) ?
	    owner->touchFirmwarePanel(out, size) : 0;
}

/* Read-only raw firmware access for the W2 Wi-Fi loader. Requests are
 * aligned to the controller's 4 KiB firmwareRead blocks. */
extern "C" int
gta4l_emmc_wifi_ready(void)
{
	return (__atomic_load_n(&gta4l_touchfw_owner, __ATOMIC_ACQUIRE) !=
	    nullptr) ? 1 : 0;
}

extern "C" int
gta4l_emmc_wifi_read(uint64_t firstSector, uint32_t sectors,
    void *destination)
{
	Gta4lEmmcBlock *owner =
	    __atomic_load_n(&gta4l_touchfw_owner, __ATOMIC_ACQUIRE);

	if ((owner == nullptr) || (destination == nullptr) ||
	    (sectors == 0u) ||
	    ((firstSector % GTA4L_TOUCH_FW_SECTORS_PER_BLOCK) != 0u) ||
	    ((sectors % GTA4L_TOUCH_FW_SECTORS_PER_BLOCK) != 0u)) {
		return 0;
	}
	return owner->firmwareRead(firstSector,
	    sectors / GTA4L_TOUCH_FW_SECTORS_PER_BLOCK, destination) ? 1 : 0;
}

unsigned
Gta4lEmmcBlock::storeGptCheck(void)
{
	unsigned valid;

	if (reportLock == nullptr) {
		return 0;
	}
	IOLockLock(reportLock);
	valid = ((report.windows_valid != 0u) &&
	    (report.windows_published == 2u)) ? 1u : 0u;
	IOLockUnlock(reportLock);
	return valid;
}

/* --- gta4l-log: the opt-in raw msgbuf window in userdata's tail reserve ---
 *
 * The window is disjoint from the Data store by construction: it lives in
 * the last 4096 4 KiB blocks of userdata, inside the 1024 MiB reserve, and
 * the store plan always ends at the reserve's first block. Writes reuse the
 * qualified ADMA2 4 KiB slot path behind the same controller gate, keep
 * their own failure latch, and never touch storeArmed or storeWriteFailed.
 * The flush thread ticks once a second; a gta4l-deadline boot is therefore
 * complete up to the last second before the panic, and the panic line
 * itself stays screen-only because panic-context media I/O is not
 * qualified. */

/* A one-second tick keeps at most the last second of msgbuf out of the
 * window; the deadline panic reads whatever the last tick wrote because
 * media I/O in panic context is not qualified. */
#define GTA4L_LOG_INTERVAL_MS 1000u
#define GTA4L_LOG_MSGBUF_MAX (1024u * 1024u)

bool
Gta4lEmmcBlock::logWrite(uint64_t lba, const uint8_t *block,
    uint32_t *reason)
{
	int rc;

	if (gta4l_log_sector(&logPlan, lba,
	    GTA4L_LOG_SECTORS_PER_BLOCK, reason) == 0) {
		return false;
	}
	if (lba > 0xFFFFFFFFull) {
		if (reason != nullptr) {
			*reason = GTA4L_LOG_OVERFLOW;
		}
		return false;
	}
	/* The caller holds the controller gate; storeWriteMulti uses the
	 * existing ADMA table and bounce buffer or the CMD24 fallback. */
	rc = storeWriteMulti((uint32_t)lba, block);
	if (rc != GTA4L_EMMC_OK) {
		if (reason != nullptr) {
			*reason = GTA4L_LOG_MEDIA;
		}
		return false;
	}
	return true;
}

bool
Gta4lEmmcBlock::logFlushLocked(void)
{
	const uint8_t *buffer;
	struct gta4l_log_block block;
	struct gta4l_log_chunk chunk;
	uint32_t bufx;
	uint32_t flags;
	uint32_t reason = GTA4L_LOG_OK;
	uint32_t size;
	uint64_t lba;

	if (!logArmed || logFailed || (logBlock == nullptr)) {
		return false;
	}
	if ((msgbufp == nullptr) || (msgbufp->msg_bufc == nullptr)) {
		return false;
	}
	size = (uint32_t)msgbufp->msg_size;
	if ((size < 64u) || (size > GTA4L_LOG_MSGBUF_MAX)) {
		return false;
	}
	bufx = (uint32_t)msgbufp->msg_bufx;
	if (bufx >= size) {
		bufx %= size;
	}
	buffer = (const uint8_t *)msgbufp->msg_bufc;
	if (!logStarted) {
		logNextOff = gta4l_log_text_start(buffer, size, bufx);
		logStarted = true;
	}
	flags = 0;
	/* pending is bounded by msgbuf's size, so it cannot exceed the
	 * window. If the producer laps this reader between ticks the copied
	 * bytes stay in order, but the first bytes of the burst are already
	 * gone; without a producer-side byte counter the reader cannot see
	 * that, so it is documented rather than guessed. */
	while (gta4l_log_chunk_next(size, logNextOff, bufx,
	    GTA4L_LOG_PAYLOAD_BYTES, &chunk)) {
		bzero(&block, sizeof(block));
		block.generation = logGeneration;
		block.seq = logSeq;
		block.msgbuf_offset = chunk.offset;
		block.bytes = (uint16_t)chunk.bytes;
		block.flags = (uint16_t)flags;
		if (logSeq == 0u) {
			block.flags |= GTA4L_LOG_FLAG_START;
		}
		if (gta4l_log_block_encode(&block, buffer + chunk.offset,
		    logBlock) == 0) {
			logFailed = true;
			logArmed = false;
			logFailures++;
			IOLog("GTA4L-LOG: encode failed at seq %u\n",
			    logSeq);
			return false;
		}
		lba = logPlan.first_lba +
		    (uint64_t)gta4l_log_block_slot(logSeq) *
		    GTA4L_LOG_SECTORS_PER_BLOCK;
		if (!logPanic) IOLockLock(gate);
		bool written = logWrite(lba, logBlock, &reason);
		if (!logPanic) IOLockUnlock(gate);
		if (!written) {
			logFailed = true;
			logArmed = false;
			logFailures++;
			IOLog("GTA4L-LOG: write failed at seq %u lba %llu: "
			    "%s\n", logSeq, (unsigned long long)lba,
			    gta4l_log_reason_string(reason));
			return false;
		}
		logNextOff = (chunk.offset + chunk.bytes) % size;
		logSeq++;
		flags = 0;
	}
	return true;
}

void
Gta4lEmmcBlock::logFlushNow(bool wait)
{
	if (!logArmed || (logLock == nullptr)) {
		return;
	}
	if (wait) {
		IOLockLock(logLock);
	} else if (!IOLockTryLock(logLock)) {
		/* The periodic flush owns the records; the deadline hook must
		 * never wait on media behind this lock. */
		return;
	}
	(void)logFlushLocked();
	IOLockUnlock(logLock);
}

int
Gta4lEmmcBlock::logStart(void)
{
	struct gta4l_log_geometry geometry;
	struct gta4l_log_header header;
	struct gta4l_log_header newest;
	struct gta4l_log_plan plan;
	uint8_t *slots = nullptr;
	uint8_t ext_csd[GTA4L_EMMC_EXT_CSD_BYTES];
	uint64_t image = 0;
	uint32_t generation = 1u;
	uint32_t published = 0;
	uint32_t reason = GTA4L_LOG_OK;
	uint32_t slot;
	uint32_t value = 0;
	uint64_t lba;
	int result = 0;

	if (logArmed ||
	    !PE_parse_boot_argn("gta4l-log", &value, sizeof(value)) ||
	    (value != 1u)) {
		return 0;
	}
	value = 0u;
	if (PE_parse_boot_argn("gta4l-deadline", &value, sizeof(value))) {
		logDeadline = value;
	}
	value = 0u;
	if (PE_parse_boot_argn("gta4l-emmc-trace", &value, sizeof(value)) &&
	    (value >= 1u) && (value <= 60u)) {
		g_emmc_trace_interval_s = value;
	}
	if ((gate == nullptr) || !online || (capacityBlocks == 0u)) {
		IOLog("GTA4L-LOG: no driver\n");
		return 0;
	}
	if (!userdataValid) {
		IOLog("GTA4L-LOG: userdata unknown\n");
		return 0;
	}
	IOLockLock(reportLock);
	image = report.windows_image_bytes;
	published = report.windows_published;
	IOLockUnlock(reportLock);
	if ((image == 0u) || (published != 2u)) {
		IOLog("GTA4L-LOG: no verified layout\n");
		return 0;
	}
	bzero(&geometry, sizeof(geometry));
	geometry.partition_first_lba = userdataFirstLba;
	geometry.partition_last_lba = userdataFirstLba + userdataBlocks - 1u;
	geometry.root_image_bytes = image;
	geometry.reserve_blocks = GTA4L_EMMC_STORE_RESERVE_BLOCKS;
	geometry.guard_blocks = GTA4L_EMMC_STORE_GUARD_BLOCKS;
	if (gta4l_log_plan_build(&geometry, &plan, &reason) == 0) {
		IOLog("GTA4L-LOG: window refused: %s\n",
		    gta4l_log_reason_string(reason));
		return 0;
	}
	slots = (uint8_t *)IOMallocAligned(2u * GTA4L_LOG_BLOCK_BYTES,
	    PAGE_SIZE);
	logBlock = (uint8_t *)IOMallocAligned(GTA4L_LOG_BLOCK_BYTES,
	    PAGE_SIZE);
	logLock = IOLockAlloc();
	if ((slots == nullptr) || (logBlock == nullptr) ||
	    (logLock == nullptr)) {
		IOLog("GTA4L-LOG: buffer allocation failed\n");
		goto out;
	}
	IOLockLock(gate);
	if (!storeVerifyGpt()) {
		IOLockUnlock(gate);
		IOLog("GTA4L-LOG: gpt refused\n");
		goto out;
	}
	/* Same media contract as the store: a card cache that is enabled can
	 * reorder or lose the slot, so the window refuses to write. */
	if ((gta4l_emmc_read_ext_csd(&host, ext_csd) != GTA4L_EMMC_OK) ||
	    ((ext_csd[GTA4L_EMMC_EXT_CSD_CACHE_CTRL_OFF] & 1u) != 0u)) {
		IOLockUnlock(gate);
		IOLog("GTA4L-LOG: ext_csd or cache refused\n");
		goto out;
	}
	if ((gta4l_emmc_read_block(&host, plan.first_lba, slots) !=
	    GTA4L_EMMC_OK) ||
	    (gta4l_emmc_read_block(&host,
	    plan.first_lba + GTA4L_LOG_SECTORS_PER_BLOCK,
	    slots + GTA4L_LOG_BLOCK_BYTES) != GTA4L_EMMC_OK)) {
		IOLockUnlock(gate);
		IOLog("GTA4L-LOG: header read failed\n");
		goto out;
	}
	if (gta4l_log_header_newest(slots,
	    slots + GTA4L_LOG_BLOCK_BYTES, &newest, &slot)) {
		generation = newest.generation + 1u;
		if (generation == 0u) {
			generation = 1u;
		}
	}
	bzero(&header, sizeof(header));
	header.generation = generation;
	header.seq = 0u;
	header.first_lba = plan.first_lba;
	header.window_blocks = GTA4L_LOG_WINDOW_BLOCKS;
	header.data_blocks = GTA4L_LOG_DATA_BLOCKS;
	bzero(slots, 2u * GTA4L_LOG_BLOCK_BYTES);
	slot = gta4l_log_header_encode(&header, slots);
	if (slot == 0xFFFFFFFFu) {
		IOLockUnlock(gate);
		IOLog("GTA4L-LOG: header encode failed\n");
		goto out;
	}
	logPlan = plan;
	lba = plan.first_lba +
	    (uint64_t)slot * GTA4L_LOG_SECTORS_PER_BLOCK;
	result = logWrite(lba, slots, &reason) ? 1 : 0;
	IOLockUnlock(gate);
	if (result == 0) {
		IOLog("GTA4L-LOG: header write failed: %s\n",
		    gta4l_log_reason_string(reason));
		goto out;
	}
	logGeneration = generation;
	logSeq = 0u;
	logNextOff = 0u;
	logFailures = 0u;
	logStarted = false;
	logFailed = false;
	logArmed = true;
	gta4l_log_owner = this;
	IOLog("GTA4L-LOG: gen=%u slot=%u lba=%llu blocks=%u reserve=%u "
	    "deadline=%u\n", generation, slot,
	    (unsigned long long)plan.first_lba,
	    (uint32_t)GTA4L_LOG_WINDOW_BLOCKS,
	    (uint32_t)GTA4L_EMMC_STORE_RESERVE_BLOCKS, logDeadline);
	(void)logFlushNow(false);
	retain();
	if (kernel_thread_start(&Gta4lEmmcBlock::logEntry, this,
	    &logThread) != KERN_SUCCESS) {
		release();
		logThread = nullptr;
		logArmed = false;
		gta4l_log_owner = nullptr;
		IOLog("GTA4L-LOG: thread start failed\n");
		result = 0;
	}
	if (logThread != nullptr) {
		thread_deallocate(logThread);
		logThread = nullptr;
	}
out:
	if (slots != nullptr) {
		IOFreeAligned(slots, 2u * GTA4L_LOG_BLOCK_BYTES);
	}
	if (result == 0) {
		logArmed = false;
		if (gta4l_log_owner == this) {
			gta4l_log_owner = nullptr;
		}
		if (logLock != nullptr) {
			IOLockFree(logLock);
			logLock = nullptr;
		}
		if (logBlock != nullptr) {
			IOFreeAligned(logBlock, GTA4L_LOG_BLOCK_BYTES);
			logBlock = nullptr;
		}
	}
	return result;
}

void
Gta4lEmmcBlock::logStopNow(void)
{
	logArmed = false;
	if (gta4l_log_owner == this) {
		gta4l_log_owner = nullptr;
	}
}

/* Panic context (gta4l_panic_recovery, after the panic screen has drawn): XNU's panic message never reaches msgbuf, so the
 * screen's copy of it (boot_progress_panic_text) is appended there and the window flushed once more, without the log or
 * controller lock: the other CPUs are stopped and may have died holding either. A command another CPU left in flight
 * makes this write fail; the reset follows either way. */
void
Gta4lEmmcBlock::logPanicFlush(const char *text)
{
	static const char kHead[] = "\nGTA4L-PANIC ";
	uint32_t size, bufx;
	char *buf;

	if (!logArmed || logFailed || (logBlock == nullptr) || (msgbufp == nullptr) || (msgbufp->msg_bufc == nullptr)) {
		return;
	}
	size = (uint32_t)msgbufp->msg_size;
	if ((size < 64u) || (size > GTA4L_LOG_MSGBUF_MAX)) {
		return;
	}
	buf = msgbufp->msg_bufc;
	bufx = (uint32_t)msgbufp->msg_bufx % size;
	auto put = [&](char c) {
		buf[bufx] = c;
		bufx = (bufx + 1u) % size;
	};
	for (const char *c = kHead; *c; ++c) put(*c);
	for (uint32_t i = 0; text != nullptr && i < 2047u && text[i] != 0; ++i) put(text[i]);
	put('\n');
	msgbufp->msg_bufx = (int)bufx;
	__asm__ volatile("dsb sy" ::: "memory");
	logPanic = true;
	(void)logFlushLocked();
}

extern "C" void
gta4l_log_panic_flush(const char *text)
{
	if (gta4l_log_owner != nullptr) {
		gta4l_log_owner->logPanicFlush(text);
	}
}

extern "C" void
gta4l_log_flush_now(void)
{
	if (gta4l_log_owner != nullptr) {
		gta4l_log_owner->logFlushNow(true);
	}
}

void
Gta4lEmmcBlock::logEntry(void *context, wait_result_t waitResult)
{
	Gta4lEmmcBlock *self = static_cast<Gta4lEmmcBlock *>(context);
	uint32_t ticks = 0u;

	(void)waitResult;
	while ((self != nullptr) && self->logArmed) {
		IOSleep(GTA4L_LOG_INTERVAL_MS);
		if (!self->logArmed) {
			break;
		}
		ticks++;
		if ((g_emmc_trace_interval_s != 0u) && (ticks <= 300u) &&
		    ((ticks % g_emmc_trace_interval_s) == 0u)) {
			gta4l_emmc_trace_print();
		}
		if ((ticks <= 300u) &&
		    ((ticks % GTA4L_EMMC_BLOCK_IRQ_LOG_TICKS) == 0u)) {
			self->irqReport(true);
		}
		self->logFlushNow(true);
	}
	if (self != nullptr) {
		self->release();
	}
	thread_terminate(current_thread());
}

extern volatile uint64_t native_ram_block_bytes;

void
Gta4lEmmcBlock::runScratch(void)
{
	/*
	 * Retired. The legacy scratch LBA 0x03000000 now lies inside the
	 * installed 6 GiB page-slot area, so writing it can destroy live Data.
	 * The size guard that used to protect the expanded layouts read
	 * native_ram_block_bytes, which is still 0 when this report thread runs
	 * (and after a failed RamBlock start), so it could pass when it must
	 * not. Refuse unconditionally; the boot argument is no longer wired to
	 * this function.
	 */
	IOLog("GTA4L-EMMC SCRATCH: retired; refusing LBA %llu\n",
	    (unsigned long long)GTA4L_EMMC_SCRATCH_LBA);
	return;
#if 0
	uint8_t *original = nullptr;
	uint8_t *pattern = nullptr;
	uint8_t *readback = nullptr;
	uint8_t *guards = nullptr;
	uint8_t ext_csd[GTA4L_EMMC_EXT_CSD_BYTES];
	const uint64_t lba = GTA4L_EMMC_SCRATCH_LBA;
	const uint64_t before = lba - 8u;
	const uint64_t after = lba + 8u;
	uint32_t rc = 0u;
	uint32_t stage = 0u;
	uint32_t pw = 0u;
	uint32_t pr = 0u;
	uint32_t rw = 0u;
	uint32_t rr = 0u;
	uint32_t gd = 0u;
	uint32_t cc = 0xffffffffu;
	uint32_t ph = 0u;
	uint32_t fed = 0u;
	uint32_t c13a = 0u;
	uint32_t c13t = 0u;
	uint32_t t13a = 0u;
	uint32_t t13t = 0u;
	uint32_t sok = 0u;
	uint32_t flba = 0u;
	int ferr = 0;
	uint32_t fr1 = 0u;
	uint32_t fpresent = 0u;
	uint32_t fnormal = 0u;
	uint32_t ferror = 0u;
	uint32_t index;
	uint32_t sector;
	uint32_t word;
	int wr;

	if ((gate == nullptr) || (capacityBlocks == 0u)) {
		stage = 1u;
		rc = 1u;
		goto done;
	}
	original = (uint8_t *)IOMallocAligned(GTA4L_EMMC_BLOCK_BYTES * 8u,
	    PAGE_SIZE);
	pattern = (uint8_t *)IOMallocAligned(GTA4L_EMMC_BLOCK_BYTES * 8u,
	    PAGE_SIZE);
	readback = (uint8_t *)IOMallocAligned(GTA4L_EMMC_BLOCK_BYTES * 8u,
	    PAGE_SIZE);
	guards = (uint8_t *)IOMallocAligned(GTA4L_EMMC_BLOCK_BYTES * 16u,
	    PAGE_SIZE);
	if ((original == nullptr) || (pattern == nullptr) ||
	    (readback == nullptr) || (guards == nullptr)) {
		stage = 2u;
		rc = 1u;
		goto done;
	}
	IOLockLock(gate);
	if (!storeVerifyGpt()) {
		stage = 3u;
		rc = 1u;
		goto unlock;
	}
	if (((lba % 8u) != 0u) || (lba < userdataFirstLba) ||
	    ((lba + 8u) > (userdataFirstLba + userdataBlocks))) {
		stage = 4u;
		rc = 1u;
		goto unlock;
	}
	if (gta4l_emmc_read_ext_csd(&host, ext_csd) != GTA4L_EMMC_OK) {
		stage = 5u;
		rc = 1u;
		goto unlock;
	}
	cc = ext_csd[GTA4L_EMMC_EXT_CSD_CACHE_CTRL_OFF] & 1u;
	if (cc != 0u) {
		stage = 6u;
		rc = 1u;
		goto unlock;
	}
	for (index = 0u; index < 8u; index++) {
		if (gta4l_emmc_read_block(&host, before + index,
		    guards + index * GTA4L_EMMC_BLOCK_BYTES) !=
		    GTA4L_EMMC_OK) {
			stage = 7u;
			rc = 1u;
			goto unlock;
		}
	}
	for (index = 0u; index < 8u; index++) {
		if (gta4l_emmc_read_block(&host, lba + index,
		    original + index * GTA4L_EMMC_BLOCK_BYTES) !=
		    GTA4L_EMMC_OK) {
			stage = 8u;
			rc = 1u;
			goto unlock;
		}
	}
	for (index = 0u; index < 8u; index++) {
		if (gta4l_emmc_read_block(&host, after + index,
		    guards + GTA4L_EMMC_BLOCK_BYTES * 8u +
		    index * GTA4L_EMMC_BLOCK_BYTES) != GTA4L_EMMC_OK) {
			stage = 9u;
			rc = 1u;
			goto unlock;
		}
	}
	/* Every byte, not only the first sector: the earlier candidate filled
	 * 512 bytes and submitted the same buffer eight times. */
	for (index = 0u;
	    index < ((GTA4L_EMMC_BLOCK_BYTES * 8u) / 4u); index++) {
		word = 0xa5c30000u ^ (index * 0x01010101u);
		memcpy(pattern + index * 4u, &word, 4u);
	}
	for (sector = 0u; sector < 8u; sector++) {
		wr = gta4l_emmc_write_sector(&host, (uint32_t)(lba + sector),
		    pattern + sector * GTA4L_EMMC_BLOCK_BYTES);
		t13a += host.cmd13_attempts;
		t13t += host.cmd13_timeouts;
		if (wr != GTA4L_EMMC_OK) {
			stage = 10u;
			rc = 1u;
			flba = (uint32_t)(lba + sector);
			ph = host.write_phase;
			fed = host.write_fed;
			c13a = host.cmd13_attempts;
			c13t = host.cmd13_timeouts;
			ferr = wr;
			fr1 = host.card_status;
			fpresent = host.fail_present;
			fnormal = host.fail_normal;
			ferror = host.fail_error;
			goto unlock;
		}
		sok++;
	}
	pw = 1u;
	for (sector = 0u; sector < 8u; sector++) {
		if (gta4l_emmc_read_block(&host, lba + sector,
		    readback + sector * GTA4L_EMMC_BLOCK_BYTES) !=
		    GTA4L_EMMC_OK) {
			stage = 11u;
			rc = 1u;
			goto unlock;
		}
	}
	if (memcmp(readback, pattern, GTA4L_EMMC_BLOCK_BYTES * 8u) != 0) {
		stage = 12u;
		rc = 1u;
		goto unlock;
	}
	pr = 1u;
	for (sector = 0u; sector < 8u; sector++) {
		wr = gta4l_emmc_write_sector(&host, (uint32_t)(lba + sector),
		    original + sector * GTA4L_EMMC_BLOCK_BYTES);
		t13a += host.cmd13_attempts;
		t13t += host.cmd13_timeouts;
		if (wr != GTA4L_EMMC_OK) {
			stage = 13u;
			rc = 1u;
			flba = (uint32_t)(lba + sector);
			ph = host.write_phase;
			fed = host.write_fed;
			c13a = host.cmd13_attempts;
			c13t = host.cmd13_timeouts;
			ferr = wr;
			fr1 = host.card_status;
			fpresent = host.fail_present;
			fnormal = host.fail_normal;
			ferror = host.fail_error;
			goto unlock;
		}
		sok++;
	}
	rw = 1u;
	for (sector = 0u; sector < 8u; sector++) {
		if (gta4l_emmc_read_block(&host, lba + sector,
		    readback + sector * GTA4L_EMMC_BLOCK_BYTES) !=
		    GTA4L_EMMC_OK) {
			stage = 14u;
			rc = 1u;
			goto unlock;
		}
	}
	if (memcmp(readback, original, GTA4L_EMMC_BLOCK_BYTES * 8u) != 0) {
		stage = 15u;
		rc = 1u;
		goto unlock;
	}
	rr = 1u;
	for (index = 0u; index < 8u; index++) {
		if (gta4l_emmc_read_block(&host, before + index,
		    readback + index * GTA4L_EMMC_BLOCK_BYTES) !=
		    GTA4L_EMMC_OK) {
			stage = 16u;
			rc = 1u;
			goto unlock;
		}
	}
	if (memcmp(readback, guards, GTA4L_EMMC_BLOCK_BYTES * 8u) != 0) {
		stage = 17u;
		rc = 1u;
		goto unlock;
	}
	for (index = 0u; index < 8u; index++) {
		if (gta4l_emmc_read_block(&host, after + index,
		    readback + index * GTA4L_EMMC_BLOCK_BYTES) !=
		    GTA4L_EMMC_OK) {
			stage = 18u;
			rc = 1u;
			goto unlock;
		}
	}
	if (memcmp(readback, guards + GTA4L_EMMC_BLOCK_BYTES * 8u,
	    GTA4L_EMMC_BLOCK_BYTES * 8u) != 0) {
		stage = 19u;
		rc = 1u;
		goto unlock;
	}
	gd = 1u;
unlock:
	IOLockUnlock(gate);
done:
	panic("GTA4L-EMMC SCRATCH: rc=%u st=%u ph=%u fed=%u c13a=%u c13t=%u "
	    "t13a=%u t13t=%u lba=0x%x sok=%u flba=0x%x err=%d r1=0x%x "
	    "ps=0x%x ni=0x%x ei=0x%x pw=%u pr=%u rw=%u rr=%u gd=%u cc=%u",
	    rc, stage, ph, fed, c13a, c13t, t13a, t13t, (unsigned)lba, sok,
	    flba, ferr, fr1, fpresent, fnormal, ferror, pw, pr, rw, rr, gd,
	    cc);
#endif /* 0 */
}

/* The kernel can reach the Data mount before runWindows() has published the
 * verified windows and registered the owner. Persistence was requested, so
 * wait for the owner rather than behaving as if the store were absent; a
 * timeout refuses the mount instead of publishing a volatile Data volume. */
#define GTA4L_EMMC_STORE_OWNER_WAIT_MS 60000u
#define GTA4L_EMMC_STORE_OWNER_POLL_MS 50u

static bool
gta4l_store_owner_wait(uint32_t *waitedMs)
{
	uint32_t waited = 0u;

	while ((gta4l_store_owner == nullptr) &&
	    (waited < GTA4L_EMMC_STORE_OWNER_WAIT_MS)) {
		IOSleep(GTA4L_EMMC_STORE_OWNER_POLL_MS);
		waited += GTA4L_EMMC_STORE_OWNER_POLL_MS;
#ifdef GTA4L_EMMC_BLOCK_HOST_TEST
		if ((gta4l_store_owner == nullptr) &&
		    (gta4l_test_store_owner_hook != nullptr)) {
			gta4l_test_store_owner_hook();
		}
#endif
	}
	if (waitedMs != nullptr) {
		*waitedMs = waited;
	}
	return (gta4l_store_owner != nullptr);
}

extern "C" unsigned
native_ufs_store_mode(void)
{
	uint32_t value = 0;
	unsigned mode;

	if (gta4l_store_owner != nullptr) {
		mode = gta4l_store_owner->storeMode();
	} else if (PE_parse_boot_argn("gta4l-data-persist", &value,
	    sizeof(value)) && (value <= 3u)) {
		/* RamBlock asks before runWindows() registers the owner. Report
		 * the requested policy so it never takes the volatile path
		 * while persistence was asked for. */
		mode = (unsigned)value;
	} else {
		mode = 0u;
	}
	__atomic_store_n(&g_store_mode_reported, mode, __ATOMIC_RELAXED);

	/* RamBlock knows read-only (1) and read-write (2). Resume (3) uses the
	 * read-write path only after storeOpen validated the exact header. */
	return (mode == 3u) ? 2u : mode;
}

extern "C" int
native_ufs_store_open(uint64_t blocks, uint64_t *firstLba,
    const char **why)
{
	uint64_t openBegin = gta4l_stats_now_us();
	uint32_t waitedMs = 0u;
	Gta4lEmmcBlock *owner = nullptr;
	int result;

	__atomic_store_n(&g_store_open_call_us, openBegin, __ATOMIC_RELAXED);
	g_store_open_calls++;
	if (!gta4l_store_owner_wait(&waitedMs) ||
	    ((owner = gta4l_store_owner) == nullptr)) {
		__atomic_store_n(&g_store_open_wait_us,
		    gta4l_stats_now_us() - openBegin, __ATOMIC_RELAXED);
		IOLog("GTA4L-EMMC STORE: open refused: owner timeout after "
		    "%u ms\n", waitedMs);
		if (why != nullptr) {
			*why = "owner timeout";
		}
		snprintf(g_store_why, sizeof(g_store_why), "owner timeout");
		return 0;
	}
	__atomic_store_n(&g_store_open_wait_us,
	    gta4l_stats_now_us() - openBegin, __ATOMIC_RELAXED);
	result = owner->storeOpen(blocks, firstLba, why);
	g_store_open_mode = owner->storeMode();
	if (result == 0) {
		snprintf(g_store_why, sizeof(g_store_why), "%s",
		    ((why != nullptr) && (*why != nullptr) && (**why != 0)) ?
		    *why : "unknown");
		IOLog("GTA4L-EMMC STORE: mode=%u open refused: %s\n",
		    owner->storeMode(),
		    ((why != nullptr) && (*why != nullptr) && (**why != 0)) ?
		    *why : "unknown");
		/* A refused store mount is followed by a panic; give the log
		 * window one tick to flush the reason before it stops. */
		IOSleep(1500u);
	}
	return result;
}

extern "C" int
native_ufs_store_read(uint64_t relativeBlock, uint32_t blocks,
    void *destination)
{
	return (gta4l_store_owner != nullptr) ?
	    gta4l_store_owner->storeRead(relativeBlock, blocks,
	    destination) : 0;
}

extern "C" int
native_ufs_store_write(uint64_t relativeBlock, uint32_t blocks,
    const void *source)
{
	return (gta4l_store_owner != nullptr) ?
	    gta4l_store_owner->storeWrite(relativeBlock, blocks, source) : 0;
}

extern "C" int
native_ufs_store_write_sector(uint64_t relativeBlock, uint32_t sector,
    const void *source)
{
	return (gta4l_store_owner != nullptr) ?
	    gta4l_store_owner->storeWriteSector(relativeBlock, sector,
	    source) : 0;
}

extern "C" int
native_ufs_store_sync(void)
{
	return (gta4l_store_owner != nullptr) ?
	    gta4l_store_owner->storeSync() : 0;
}

extern "C" unsigned
native_ufs_store_gpt_check(void)
{
	return (gta4l_store_owner != nullptr) ?
	    gta4l_store_owner->storeGptCheck() : 0u;
}

/* The prelinked original storage class has no exported doUnmap or
 * provision-status implementation, while the provider's vtable inherits
 * those slots. Keep these local so the original class's exported names
 * still resolve to its own methods. The host test supplies its own. */
#if !defined(GTA4L_EMMC_BLOCK_HOST_TEST)
__attribute__((visibility("hidden"))) IOReturn
IOBlockStorageDevice::doUnmap(IOBlockStorageDeviceExtent *, UInt32,
    IOStorageUnmapOptions)
{
	return kIOReturnUnsupported;
}

__attribute__((visibility("hidden"))) IOReturn
IOBlockStorageDevice::doGetProvisionStatus(UInt64, UInt64, UInt32 *,
    IOBlockStorageProvisionDeviceExtent *, IOStorageGetProvisionStatusOptions)
{
	return kIOReturnUnsupported;
}
#endif /* !GTA4L_EMMC_BLOCK_HOST_TEST */
#endif

#if GTA4L_EMMC_BLOCK_VERIFY_BUILT

static void
gta4l_verified_reset(void)
{
	uint32_t index;

	for (index = 0; index < 2u; index++) {
		if (gta4l_verified_window[index].envelope != nullptr) {
			IOFree(gta4l_verified_window[index].envelope,
			    GTA4L_EMMC_BLOCK_VERIFY_HEADER_BYTES +
			    GTA4L_EMMC_BLOCK_VERIFY_SIGNATURE_BYTES +
			    gta4l_verified_window[index].table_bytes);
			gta4l_verified_window[index].envelope = nullptr;
		}
		bzero(&gta4l_verified_window[index],
		    sizeof(gta4l_verified_window[index]));
	}
	gta4l_root_mount_seen = false;
}

static struct gta4l_verified_window_state *
gta4l_verified_by_label(const char *label)
{
	uint32_t index;

	if (label == nullptr) {
		return nullptr;
	}
	for (index = 0; index < 2u; index++) {
		if ((gta4l_verified_window[index].ready != 0u) &&
		    (gta4l_verified_window[index].label != nullptr) &&
		    (strcmp(gta4l_verified_window[index].label, label) == 0)) {
			return &gta4l_verified_window[index];
		}
	}
	return nullptr;
}

struct gta4l_verify_completion {
	IOReturn status;
	UInt64 actual;
	bool called;
};

static void
gta4l_verify_completion_action(void *target, void *parameter,
    IOReturn status, IOByteCount actual)
{
	struct gta4l_verify_completion *record =
	    (struct gta4l_verify_completion *)target;

	(void)parameter;
	record->status = status;
	record->actual = actual;
	record->called = true;
}

bool
Gta4lEmmcBlock::ownerReadInto(uint8_t *dest, uint32_t destBytes,
    UInt64 blockNumber, uint32_t nblks, IOReturn *status, UInt64 *actual)
{
	enum gta4l_emmc_block_request_result check;
	uint64_t completed = 0;
	int result;

	if ((dest == nullptr) || (status == nullptr) || (actual == nullptr) ||
	    (nblks == 0u) ||
	    (destBytes < nblks * GTA4L_EMMC_BLOCK_BYTES)) {
		return false;
	}
	if ((blockNumber >= (UInt64)capacityBlocks) ||
	    (nblks > (UInt64)capacityBlocks - blockNumber)) {
		return false;
	}
	if (gate == nullptr) {
		return false;
	}
	check = gta4l_emmc_block_request_check(capacityBlocks, blockNumber,
	    nblks, destBytes, GTA4L_EMMC_BLOCK_DIRECTION_READ,
	    online ? 1 : 0);
	if (check == GTA4L_EMMC_BLOCK_REQUEST_NOT_WRITABLE) {
		*status = kIOReturnNotWritable;
		*actual = 0;
		return true;
	}
	if (check == GTA4L_EMMC_BLOCK_REQUEST_TOO_LARGE) {
		*status = kIOReturnMessageTooLarge;
		*actual = 0;
		return true;
	}
	if (check == GTA4L_EMMC_BLOCK_REQUEST_BAD_ARGUMENT) {
		*status = kIOReturnBadArgument;
		*actual = 0;
		return true;
	}
#ifdef GTA4L_EMMC_BLOCK_HOST_TEST
	if (gta4l_test_owner_read_into_hook != nullptr) {
		(void)gta4l_test_owner_read_into_hook(this, dest, destBytes,
		    blockNumber, nblks, status, actual);
		return true;
	}
#endif
	IOLockLock(gate);
	if (!online) {
		IOLockUnlock(gate);
		*status = kIOReturnNoMedia;
		*actual = 0;
		return true;
	}
	requestKernelBuffer = dest;
	requestKernelBytes = destBytes;
	if (qualCapture.pending &&
	    (blockNumber == qualCapture.block) &&
	    (nblks == qualCapture.nblks) &&
	    (destBytes == qualCapture.bytes)) {
		if (qualCapture.active || qualCapture.captured) {
			qualCapture.ambiguous = true;
		} else {
			qualCapture.active = true;
			qualCapture.copied = 0;
			qualCapture.matches = 0;
			qualCapture.mismatch_valid = 0;
			qualCapture.mismatch_offset = 0;
			qualCapture.cmd17 = 0;
			qualCapture.cmd18 = 0;
			qualCapture.cmd18_blocks = 0;
			qualCapture.stops = 0;
			qualCapture.stop_failures = 0;
			qualCapture.last_stop_result = 0;
		}
	}
	result = gta4l_emmc_block_read(&block, blockNumber, nblks, destBytes,
	    GTA4L_EMMC_BLOCK_READ, &completed);
	if (qualCapture.active) {
		qualCapture.result = result;
		qualCapture.completed = (completed > 0xffffffffu) ?
		    0xffffffffu : (uint32_t)completed;
		qualCapture.captured = true;
		qualCapture.active = false;
	}
	requestKernelBuffer = nullptr;
	requestKernelBytes = 0;
	if (result != GTA4L_EMMC_BLOCK_OK) {
		online = false;
	}
	IOLockUnlock(gate);
	switch (result) {
	case GTA4L_EMMC_BLOCK_OK:
		*status = kIOReturnSuccess;
		break;
	case GTA4L_EMMC_BLOCK_NOT_WRITABLE:
		*status = kIOReturnNotWritable;
		break;
	case GTA4L_EMMC_BLOCK_NO_MEDIA:
		*status = kIOReturnNoMedia;
		break;
	case GTA4L_EMMC_BLOCK_TOO_LARGE:
		*status = kIOReturnMessageTooLarge;
		break;
	case GTA4L_EMMC_BLOCK_SHORT_COPY:
		*status = kIOReturnNoMemory;
		break;
	case GTA4L_EMMC_BLOCK_IO_ERROR:
		*status = kIOReturnIOError;
		break;
	default:
		*status = kIOReturnBadArgument;
		break;
	}
	*actual = completed;
	return true;
}

bool
Gta4lEmmcBlock::verifiedWindowRead(IOMemoryDescriptor *buffer,
    UInt64 blockNumber, UInt64 nblks, IOReturn *status, UInt64 *actual)
{
	struct gta4l_verified_window_state *state;
	uint64_t start;
	uint64_t end;
	uint64_t imageBytes;
	uint64_t groupStart;
	uint64_t groupEnd;
	uint32_t groupBytes;
	uint32_t groupFirst;
	uint32_t groupLast;
	uint32_t count;
	uint32_t index;
	uint32_t runBytes;
	uint32_t slot;
	uint8_t hot;
	uint8_t *runBuffer;
	uint64_t readStart;
	bool cacheHit;

	if ((buffer == nullptr) || (status == nullptr) || (actual == nullptr) ||
	    (windowOwner == nullptr) || (verifyLock == nullptr) ||
	    (runCache[0] == nullptr) || (runCache[1] == nullptr) ||
	    (runCache[2] == nullptr) || (runCache[3] == nullptr)) {
		return false;
	}
	state = gta4l_verified_by_label(windowLabel);
	if (state == nullptr) {
		if (verifyMode || rootMode ||
		    (windowOwner->verifyMode || windowOwner->rootMode)) {
			*status = kIOReturnNotPermitted;
			return true;
		}
		return false;
	}
	if ((nblks == 0u) ||
	    (nblks > ((uint64_t)capacityBlocks - blockNumber))) {
		*status = kIOReturnBadArgument;
		return true;
	}
	start = blockNumber * GTA4L_EMMC_BLOCK_BYTES;
	end = start + nblks * GTA4L_EMMC_BLOCK_BYTES;
	imageBytes = state->image_bytes;
	if ((end < start) || (end > imageBytes)) {
		*status = kIOReturnBadArgument;
		return true;
	}
	{
		uint64_t wait_start = gta4l_verify_ticks();

		IOLockLock(verifyLock);
		__atomic_fetch_add(&gta4l_emmc_verify_lock_ticks,
		    gta4l_verify_ticks() - wait_start, __ATOMIC_RELAXED);
	}
	__atomic_fetch_add(&gta4l_emmc_verify_calls, 1, __ATOMIC_RELAXED);
	if (state->ready == 0u) {
		IOLockUnlock(verifyLock);
		*status = kIOReturnNoMedia;
		return true;
	}
	count = gta4l_emmc_block_verify_spans(imageBytes, start, end,
	    verifySpans, GTA4L_EMMC_BLOCK_VERIFY_MAX_SPANS);
	if (count == 0u) {
		IOLockUnlock(verifyLock);
		*status = kIOReturnBadArgument;
		return true;
	}
	/* The spans are contiguous and 4 KiB aligned. Read as many spans as
	 * one transport request accepts, and verify each 4 KiB span from that
	 * buffer, so a parent request pays one command per group rather than
	 * one per span. */
	for (groupFirst = 0; groupFirst < count; ) {
		groupLast = groupFirst;
		groupStart = verifySpans[groupFirst].start;
		while (groupLast + 1u < count) {
			uint64_t nextStart = verifySpans[groupLast + 1u].start;
			uint64_t nextEnd = nextStart + verifySpans[groupLast + 1u].bytes;
			uint64_t previousEnd = verifySpans[groupLast].start +
			    verifySpans[groupLast].bytes;

			if ((nextStart != previousEnd) ||
			    ((nextEnd - groupStart) >
			    GTA4L_EMMC_BLOCK_MAX_BYTES)) {
				break;
			}
			groupLast++;
		}
		groupEnd = verifySpans[groupLast].start + verifySpans[groupLast].bytes;
		groupBytes = (uint32_t)(groupEnd - groupStart);
		if ((groupBytes == 0u) ||
		    (groupBytes > GTA4L_EMMC_BLOCK_MAX_BYTES) ||
		    ((groupBytes % GTA4L_EMMC_BLOCK_BYTES) != 0u)) {
			IOLockUnlock(verifyLock);
			*status = kIOReturnBadArgument;
			return true;
		}
		/* S5z37 follow-up: direct-mapped run cache, opt-in through
		 * gta4l-emmc-runcache=1. A hit needs the group inside the
		 * slot's range. A miss reads the request itself; once the
		 * run has been seen before (hot), a miss reads the whole run
		 * so the requests that follow it are served from RAM.
		 * Random access never repeats a run, so it never pays for
		 * readahead. Every copied span is still verified against its
		 * digest, so a cached run can only fail closed. With the
		 * toggle off this is the S5z36 per-group read, which
		 * measured faster on the device. */
		slot = (uint32_t)((groupStart / GTA4L_EMMC_BLOCK_RUN_BYTES) &
		    (GTA4L_EMMC_BLOCK_RUN_SLOTS - 1u));
		cacheHit = windowOwner->runCacheMode &&
		    (runCacheBytes[slot] != 0u) &&
		    (groupStart >= runCacheStart[slot]) &&
		    ((groupStart + groupBytes) <=
		    (runCacheStart[slot] + (uint64_t)runCacheBytes[slot]));
		readStart = groupStart;
		runBytes = groupBytes;
		if (cacheHit) {
			readStart = runCacheStart[slot];
			runBytes = runCacheBytes[slot];
		} else if (windowOwner->runCacheMode) {
			uint64_t runIndex =
			    groupStart / GTA4L_EMMC_BLOCK_RUN_BYTES;
			uint64_t runStart =
			    runIndex * GTA4L_EMMC_BLOCK_RUN_BYTES;
			uint64_t runEnd =
			    runStart + GTA4L_EMMC_BLOCK_RUN_BYTES;
			uint64_t coreMax =
			    (uint64_t)GTA4L_EMMC_BLOCK_MAX_BLOCKS *
			    GTA4L_EMMC_BLOCK_BYTES;
			uint32_t history;

			hot = 0u;
			for (history = 0;
			    history < GTA4L_EMMC_BLOCK_RUN_HISTORY;
			    history++) {
				if (runHistory[history] == (runIndex + 1u)) {
					hot = 1u;
					break;
				}
			}
			runHistory[runHistoryNext %
			    GTA4L_EMMC_BLOCK_RUN_HISTORY] = runIndex + 1u;
			runHistoryNext++;
			/* The core refuses a request above MAX_BLOCKS; on the
			 * host's 512-byte test block that caps the run below
			 * the nine verify spans the buffer holds. */
			if (runEnd > runStart + coreMax) {
				runEnd = runStart + coreMax;
			}
			if (runEnd > imageBytes) {
				runEnd = imageBytes;
			}
			if ((hot != 0u) &&
			    ((groupStart + groupBytes) <= runEnd)) {
				readStart = runStart;
				runBytes = (uint32_t)(runEnd - runStart);
			}
		}
		runBuffer = runCache[slot];
		for (;;) {
			IOReturn result;
			UInt64 actual = 0;

			/* S5z37: a cached run needs no transport at all. */
			if (cacheHit) {
				break;
			}
			{
				uint64_t io_start = gta4l_verify_ticks();
				bool io_done = windowOwner->ownerReadInto(runBuffer,
				    runBytes, windowBaseBlock + readStart /
				    GTA4L_EMMC_BLOCK_BYTES,
				    runBytes / GTA4L_EMMC_BLOCK_BYTES,
				    &result, &actual);

				__atomic_fetch_add(
				    &gta4l_emmc_verify_io_ticks,
				    gta4l_verify_ticks() - io_start,
				    __ATOMIC_RELAXED);
				if (!io_done) {
					IOLockUnlock(verifyLock);
					*status = kIOReturnNoMemory;
					return true;
				}
			}
			if ((result != kIOReturnSuccess) ||
			    (actual != runBytes)) {
				IOLockUnlock(verifyLock);
				*status = (result != kIOReturnSuccess) ? result :
				    kIOReturnIOError;
#ifdef GTA4L_EMMC_BLOCK_HOST_TEST
				if (gta4l_test_spans_clobber_count != 0u) {
					gta4l_test_spans_clobber_count--;
					verifySpans[0].start = ~0ull;
					verifySpans[0].bytes = GTA4L_EMMC_BLOCK_BYTES;
				}
#endif
				if (lifetimeRootFailure(false, blockNumber,
				    *status)) {
					uint32_t retryCount;

					{
						uint64_t retry_start =
						    gta4l_verify_ticks();

						IOLockLock(verifyLock);
						__atomic_fetch_add(
						    &gta4l_emmc_verify_lock_ticks,
						    gta4l_verify_ticks() -
						    retry_start,
						    __ATOMIC_RELAXED);
					}
					if (state->ready == 0u) {
						IOLockUnlock(verifyLock);
						*status = kIOReturnNoMedia;
						return true;
					}
					retryCount =
					    gta4l_emmc_block_verify_spans(
					    imageBytes, start, end,
					    verifySpans,
					    GTA4L_EMMC_BLOCK_VERIFY_MAX_SPANS);
					if (retryCount != count) {
						IOLockUnlock(verifyLock);
						*status = kIOReturnBadArgument;
						return true;
					}
					continue;
				}
				return true;
			}
			break;
		}
		if (!cacheHit && windowOwner->runCacheMode) {
			runCacheStart[slot] = readStart;
			runCacheBytes[slot] = runBytes;
		}
		for (index = groupFirst; index <= groupLast; index++) {
			uint64_t spanOffset;
			uint64_t copyStart;
			uint64_t copyEnd;
			uint64_t phase_start;
			uint8_t *spanData;

			spanOffset = verifySpans[index].start - groupStart;
			if ((spanOffset > groupBytes) ||
			    ((uint64_t)verifySpans[index].bytes >
			    (uint64_t)groupBytes - spanOffset)) {
				IOLockUnlock(verifyLock);
				*status = kIOReturnBadArgument;
				return true;
			}
			spanData = runBuffer +
			    (verifySpans[index].start - readStart);
			phase_start = gta4l_verify_ticks();
			if (vr_verify_block(&state->view,
			    verifySpans[index].start /
			    GTA4L_EMMC_BLOCK_VERIFY_BLOCK_BYTES,
			    spanData, verifySpans[index].bytes,
			    &vr_xnu_crypto) != VR_OK) {
				state->ready = 0u;
				online = false;
				IOLockUnlock(verifyLock);
				*status = kIOReturnNotPermitted;
				(void)lifetimeRootFailure(true, blockNumber,
				    *status);
				return true;
			}
			__atomic_fetch_add(&gta4l_emmc_verify_hash_ticks,
			    gta4l_verify_ticks() - phase_start,
			    __ATOMIC_RELAXED);
			__atomic_fetch_add(&gta4l_emmc_verify_spans, 1,
			    __ATOMIC_RELAXED);
			__atomic_fetch_add(&gta4l_emmc_verify_bytes,
			    verifySpans[index].bytes, __ATOMIC_RELAXED);
#ifdef GTA4L_EMMC_BLOCK_HOST_TEST
			if (gta4l_test_spans_copy_clobber_count != 0u) {
				gta4l_test_spans_copy_clobber_count--;
				verifySpans[index].start =
				    end + GTA4L_EMMC_BLOCK_BYTES;
				verifySpans[index].bytes =
				    GTA4L_EMMC_BLOCK_BYTES;
			}
#endif
			copyStart = (start > verifySpans[index].start) ?
			    start : verifySpans[index].start;
			copyEnd = (end <
			    verifySpans[index].start + verifySpans[index].bytes) ?
			    end : verifySpans[index].start + verifySpans[index].bytes;
			if ((copyStart < start) ||
			    (copyStart < verifySpans[index].start) ||
			    (copyEnd <= copyStart) ||
			    ((copyEnd - start) >
			    (uint64_t)buffer->getLength())) {
				IOLockUnlock(verifyLock);
				*status = kIOReturnBadArgument;
				return true;
			}
			phase_start = gta4l_verify_ticks();
			if (buffer->writeBytes((IOByteCount)(copyStart - start),
			    spanData + (copyStart - verifySpans[index].start),
			    (IOByteCount)(copyEnd - copyStart)) !=
			    (IOByteCount)(copyEnd - copyStart)) {
				IOLockUnlock(verifyLock);
				*status = kIOReturnNoMemory;
				return true;
			}
			__atomic_fetch_add(&gta4l_emmc_verify_copy_ticks,
			    gta4l_verify_ticks() - phase_start,
			    __ATOMIC_RELAXED);
		}
		groupFirst = groupLast + 1u;
	}
	IOLockUnlock(verifyLock);
	*status = kIOReturnSuccess;
	*actual = nblks * GTA4L_EMMC_BLOCK_BYTES;
	return true;
}

static bool
gta4l_lifetime_transport_error(IOReturn status)
{
	return (status == kIOReturnIOError) ||
	    (status == kIOReturnTimeout) ||
	    (status == kIOReturnDMAError);
}

bool
Gta4lEmmcBlock::lifetimeRootFailure(bool verificationMismatch,
    uint64_t block, IOReturn status)
{
	bool first = false;
	bool retry = false;
	uint32_t errors;

	if ((windowOwner == nullptr) || !windowOwner->rootMode) {
		return false;
	}
	IOLockLock(windowOwner->reportLock);
	if (!windowOwner->rootErrorLatched) {
		windowOwner->rootErrorLatched = true;
		first = true;
	}
	windowOwner->rootErrors++;
	errors = windowOwner->rootErrors;
	IOLockUnlock(windowOwner->reportLock);
	if (first) {
		IOLog("GTA4L-EMMC P5 ROOT: error=1 block=%llu status=%d "
		    "verify=%u\n", (unsigned long long)block, (int)status,
		    verificationMismatch ? 1u : 0u);
	}
	if (!verificationMismatch &&
	    gta4l_lifetime_transport_error(status) &&
	    (windowOwner->rootRecoveries == 0u)) {
		windowOwner->rootRecoveries++;
		retry = windowOwner->speedRecover();
		IOLog("GTA4L-EMMC P5 ROOT: recover=%u errors=%u\n",
		    retry ? 1u : 0u, errors);
	}
	if (!retry) {
		lifetimeRootOffline();
	}
	return retry;
}

void
Gta4lEmmcBlock::lifetimeRootOffline(void)
{
	bool notify = false;
	uint64_t elapsedMs = 0;
	uint64_t hz;

	if (windowOwner == nullptr) {
		return;
	}
	IOLockLock(windowOwner->reportLock);
	if (!windowOwner->rootOfflineNotified) {
		windowOwner->rootOfflineNotified = true;
		notify = true;
	}
	IOLockUnlock(windowOwner->reportLock);
	windowOwner->online = false;
	online = false;
	if (notify) {
		windowOwner->notifyOfflineOnce();
	}
	if (windowOwner->rootPublishedTicks != 0u) {
		hz = gta4l_emmc_platform_counter_hz();
		if (hz != 0u) {
			elapsedMs = ((gta4l_emmc_platform_counter() -
			    windowOwner->rootPublishedTicks) * 1000u) / hz;
		}
	}
	IOLog("GTA4L-EMMC P5 ROOT: offline=1 errors=%u recoveries=%u "
	    "elapsed=%llu\n", windowOwner->rootErrors,
	    windowOwner->rootRecoveries, (unsigned long long)elapsedMs);
	if (gta4l_root_mount_seen) {
		return;
	}
	if (elapsedMs < GTA4L_EMMC_BLOCK_ROOT_PANIC_MS) {
		windowOwner->panicWithReportNoGate();
	}
}
#endif

#if GTA4L_EMMC_BLOCK_VERIFY_BUILT
bool
Gta4lEmmcBlock::verifyRange(const struct vr_view *view, IOMedia *media,
    const struct gta4l_emmc_block_window *window, uint64_t start,
    uint64_t end, uint32_t *blocks, uint32_t *failBlock)
{
	uint8_t *chunk;
	uint64_t aligned;
	uint64_t position;

	if ((view == nullptr) || (media == nullptr) || (window == nullptr) ||
	    (blocks == nullptr) || (failBlock == nullptr) || (end <= start) ||
	    (end > window->size)) {
		return false;
	}
	aligned = start &
	    ~((uint64_t)(GTA4L_EMMC_BLOCK_VERIFY_BLOCK_BYTES - 1u));
	chunk = (uint8_t *)IOMallocContiguous(
	    GTA4L_EMMC_BLOCK_WINDOWS_CHUNK_BYTES, PAGE_SIZE, nullptr);
	if (chunk == nullptr) {
		return false;
	}
	for (position = aligned; position < end; ) {
		uint64_t remaining = end - position;
		uint32_t bytes = (uint32_t)((remaining >
		    GTA4L_EMMC_BLOCK_WINDOWS_CHUNK_BYTES) ?
		    GTA4L_EMMC_BLOCK_WINDOWS_CHUNK_BYTES : remaining);
		uint32_t offset = 0;

		if (bytes > GTA4L_EMMC_BLOCK_VERIFY_BLOCK_BYTES) {
			bytes &= ~(GTA4L_EMMC_BLOCK_VERIFY_BLOCK_BYTES - 1u);
		}
		if (!windowsRead(media, window->offset + position, bytes,
		    chunk)) {
			IOFreeContiguous(chunk,
			    GTA4L_EMMC_BLOCK_WINDOWS_CHUNK_BYTES);
			return false;
		}
		while (offset < bytes) {
			uint64_t blockOffset = position + offset;
			uint64_t block = blockOffset /
			    GTA4L_EMMC_BLOCK_VERIFY_BLOCK_BYTES;
			uint64_t left = view->image_bytes -
			    block * GTA4L_EMMC_BLOCK_VERIFY_BLOCK_BYTES;
			uint32_t expected = (left <
			    GTA4L_EMMC_BLOCK_VERIFY_BLOCK_BYTES) ?
			    (uint32_t)left :
			    GTA4L_EMMC_BLOCK_VERIFY_BLOCK_BYTES;

			if ((expected > (bytes - offset)) ||
			    (vr_verify_block(view, block, chunk + offset,
			    expected, &vr_xnu_crypto) != VR_OK)) {
				*failBlock = (uint32_t)block;
				IOFreeContiguous(chunk,
				    GTA4L_EMMC_BLOCK_WINDOWS_CHUNK_BYTES);
				return false;
			}
			(*blocks)++;
			offset += expected;
		}
		position += bytes;
	}
	IOFreeContiguous(chunk, GTA4L_EMMC_BLOCK_WINDOWS_CHUNK_BYTES);
	return true;
}

#endif

#if GTA4L_EMMC_BLOCK_VERIFY_BUILT
static uint32_t
gta4l_verify_ms(uint64_t ticks, uint64_t hz)
{
	uint64_t ticksPerMs = hz / 1000u;

	if (ticksPerMs == 0u) {
		ticksPerMs = 1u;
	}
	return (uint32_t)(ticks / ticksPerMs);
}
#endif

bool
Gta4lEmmcBlock::runVerify(IOMedia *media,
    const struct gta4l_emmc_block_manifest *manifest)
{
	uint32_t reason = GTA4L_EMMC_BLOCK_VERIFY_REASON_NONE;
	uint32_t verified = 0;
	uint32_t failBlock = 0xffffffffu;
	uint32_t failObject = 0xffffffffu;
	uint64_t failOffset = 0;
	uint32_t failLength = 0;
	int32_t failStatus = 0;
	uint64_t failActual = 0;
	uint32_t openedOs = 0;
	uint32_t openedSystemos = 0;
	uint8_t osSha[16] = {0};
	uint8_t systemosSha[16] = {0};
	uint32_t verifyMs = 0;
	uint32_t loadMs = 0;
	uint32_t hashMs = 0;
	uint32_t openMs = 0;
	uint32_t edgeMs = 0;
	bool dmaReadFailed = false;
	bool ok = true;

#if GTA4L_EMMC_BLOCK_VERIFY_BUILT
	uint32_t index;
	uint64_t loadStart = 0;
	uint64_t openStart = 0;
	uint64_t edgeStart = 0;
	uint64_t loadTicks = 0;
	uint64_t hashTicks = 0;
	uint64_t openTicks = 0;
	uint64_t edgeTicks = 0;
	uint64_t verifyStart = gta4l_emmc_platform_counter();
	uint64_t verifyHz = gta4l_emmc_platform_counter_hz();
	static const char *labels[2] = { "OS", "SystemOS" };
	uint8_t *chunk = nullptr;

	gta4l_verified_reset();
	if ((manifest == nullptr) || (media == nullptr) ||
	    (manifest->version != GTA4L_EMMC_BLOCK_WINDOWS_VERSION_TWO) ||
	    (manifest->object_count != 2u) || (manifest->count != 2u)) {
		reason = GTA4L_EMMC_BLOCK_VERIFY_REASON_MANIFEST;
		ok = false;
	}
	chunk = (uint8_t *)IOMallocContiguous(
	    GTA4L_EMMC_BLOCK_WINDOWS_CHUNK_BYTES, PAGE_SIZE, nullptr);
	if (chunk == nullptr) {
		reason = GTA4L_EMMC_BLOCK_VERIFY_REASON_MEMORY;
		ok = false;
	}
	for (index = 0; ok && (index < 2u); index++) {
		const struct gta4l_emmc_block_window *object = nullptr;
		const uint8_t *header = (index == 0u) ?
		    gta4l_os_policy_header : gta4l_systemos_policy_header;
		const uint8_t *signature = (index == 0u) ?
		    gta4l_os_policy_signature :
		    gta4l_systemos_policy_signature;
		const char *uuidText = (index == 0u) ?
		    GTA4L_EMMC_BLOCK_WINDOWS_OS_UUID :
		    GTA4L_EMMC_BLOCK_WINDOWS_SYSTEMOS_UUID;
		uint8_t expectedUuid[GTA4L_EMMC_BLOCK_WINDOWS_UUID_BYTES];
		uint64_t offset;
		uint32_t total = GTA4L_EMMC_BLOCK_VERIFY_HEADER_BYTES +
		    GTA4L_EMMC_BLOCK_VERIFY_SIGNATURE_BYTES +
		    GTA4L_VERIFY_TABLE_BYTES(index);
		uint8_t *envelope;
		struct vr_view view;
		int status;
		uint32_t other;

		for (other = 0; other < manifest->object_count; other++) {
			if (strcmp(manifest->object[other].name,
			    (index == 0u) ? "OS.vroot" :
			    "SystemOS.vroot") == 0) {
				object = &manifest->object[other];
				break;
			}
		}
		if ((object == nullptr) ||
		    (object->size != GTA4L_VERIFY_TABLE_BYTES(index)) ||
		    (object->block_size !=
		    GTA4L_EMMC_BLOCK_WINDOWS_OBJECT_BLOCK_SIZE)) {
			reason = GTA4L_EMMC_BLOCK_VERIFY_REASON_OBJECT;
			ok = false;
			break;
		}
		envelope = (uint8_t *)IOMalloc(total);
		if (envelope == nullptr) {
			reason = GTA4L_EMMC_BLOCK_VERIFY_REASON_MEMORY;
			ok = false;
			break;
		}
		memcpy(envelope, header,
		    GTA4L_EMMC_BLOCK_VERIFY_HEADER_BYTES);
		memcpy(envelope + GTA4L_EMMC_BLOCK_VERIFY_HEADER_BYTES,
		    signature, GTA4L_EMMC_BLOCK_VERIFY_SIGNATURE_BYTES);
		loadStart = gta4l_emmc_platform_counter();
		for (offset = 0; offset < object->size; ) {
			uint64_t left = object->size - offset;
			uint32_t copy = (uint32_t)((left >
			    GTA4L_EMMC_BLOCK_WINDOWS_CHUNK_BYTES) ?
			    GTA4L_EMMC_BLOCK_WINDOWS_CHUNK_BYTES : left);
			uint32_t bytes =
			    gta4l_emmc_block_verify_request_bytes(
			    object->size, offset);

			/* A qualified DMA run reads the table directly
			 * from the userdata LBAs: the stack path costs
			 * about 3.5 ms per 32 KiB request, while the
			 * direct ADMA stream measured 25.8 MB/s. The
			 * no-DMA path keeps the media read for host
			 * coverage. */
			if (dmaEnabled && (dmaBuffer != nullptr)) {
				uint64_t lba =
				    gta4l_emmc_block_verify_lba(
				    userdataFirstLba * GTA4L_EMMC_BLOCK_BYTES,
				    object->offset, offset);

				dmaRequests++;
				dmaBlocks +=
				    bytes / GTA4L_EMMC_BLOCK_BYTES;
				if ((lba > 0xffffffffull) ||
				    ((lba + bytes / GTA4L_EMMC_BLOCK_BYTES) >
				    capacityBlocks) ||
				    !dmaRead((uint32_t)lba,
				    bytes / GTA4L_EMMC_BLOCK_BYTES,
				    bytes)) {
					reason =
					    GTA4L_EMMC_BLOCK_VERIFY_REASON_READ;
					failObject = index;
					failOffset = offset;
					failLength = bytes;
					failStatus =
					    (int32_t)kIOReturnIOError;
					failActual = 0;
					dmaReadFailed = true;
					ok = false;
					break;
				}
				memcpy(envelope +
				    GTA4L_EMMC_BLOCK_VERIFY_HEADER_BYTES +
				    GTA4L_EMMC_BLOCK_VERIFY_SIGNATURE_BYTES +
				    offset, dmaBuffer, copy);
			} else {
				IOReturn ioStatus = kIOReturnSuccess;
				UInt64 ioActual = 0;

				if (!windowsReadStatus(media,
				    object->offset + offset, bytes, chunk,
				    &ioStatus, &ioActual)) {
					reason =
					    GTA4L_EMMC_BLOCK_VERIFY_REASON_READ;
					failObject = index;
					failOffset = offset;
					failLength = bytes;
					failStatus = (int32_t)ioStatus;
					failActual = ioActual;
					ok = false;
					break;
				}
				memcpy(envelope +
				    GTA4L_EMMC_BLOCK_VERIFY_HEADER_BYTES +
				    GTA4L_EMMC_BLOCK_VERIFY_SIGNATURE_BYTES +
				    offset, chunk, copy);
			}
			offset += copy;
		}
		loadTicks += gta4l_emmc_platform_counter() - loadStart;
		if (!ok) {
			IOFree(envelope, total);
			break;
		}
		if (!gta4l_emmc_block_uuid_text(uuidText,
		    expectedUuid)) {
			IOFree(envelope, total);
			reason = GTA4L_EMMC_BLOCK_VERIFY_REASON_OBJECT;
			ok = false;
			break;
		}
		openStart = gta4l_emmc_platform_counter();
		status = vr_open(envelope, total,
		    gta4l_owner_anchor,
		    GTA4L_EMMC_BLOCK_VERIFY_GENERATION, &vr_xnu_crypto,
		    &view);
		openTicks += gta4l_emmc_platform_counter() - openStart;
		if ((status != VR_OK) ||
		    (view.image_bytes != GTA4L_VERIFY_IMAGE_BYTES(index)) ||
		    (memcmp(view.volume_uuid, expectedUuid,
		    sizeof(expectedUuid)) != 0)) {
			IOFree(envelope, total);
			reason = GTA4L_EMMC_BLOCK_VERIFY_REASON_OPEN;
			ok = false;
			break;
		}
		if (gta4l_verified_window[index].envelope != nullptr) {
			IOFree(gta4l_verified_window[index].envelope,
			    GTA4L_EMMC_BLOCK_VERIFY_HEADER_BYTES +
			    GTA4L_EMMC_BLOCK_VERIFY_SIGNATURE_BYTES +
			    gta4l_verified_window[index].table_bytes);
		}
		gta4l_verified_window[index].label = labels[index];
		gta4l_verified_window[index].uuid_text = uuidText;
		gta4l_verified_window[index].header = header;
		gta4l_verified_window[index].signature = signature;
		gta4l_verified_window[index].envelope = envelope;
		gta4l_verified_window[index].table_bytes =
		    GTA4L_VERIFY_TABLE_BYTES(index);
		gta4l_verified_window[index].blocks = view.block_count;
		gta4l_verified_window[index].image_bytes =
		    view.image_bytes;
		gta4l_verified_window[index].view = view;
		gta4l_verified_window[index].ready = 1u;
		{
			SHA384_CTX context;
			uint8_t full[48];
			uint64_t hashStart =
			    gta4l_emmc_platform_counter();

			SHA384_Init(&context);
			SHA384_Update(&context, envelope, total);
			SHA384_Final(full, &context);
			hashTicks += gta4l_emmc_platform_counter() -
			    hashStart;
			memcpy(gta4l_verified_window[index].manifest_sha384,
			    full, sizeof(full));
			memcpy((index == 0u) ? osSha : systemosSha,
			    full, 16);
		}
		if (index == 0u) {
			openedOs = 1u;
		} else {
			openedSystemos = 1u;
		}
	}
	if (chunk != nullptr) {
		IOFreeContiguous(chunk,
		    GTA4L_EMMC_BLOCK_WINDOWS_CHUNK_BYTES);
	}
	edgeStart = gta4l_emmc_platform_counter();
	for (index = 0; ok && (index < 2u); index++) {
		uint32_t other;

		for (other = 0; other < manifest->count; other++) {
			if (strcmp(manifest->window[other].name,
			    labels[index]) == 0) {
				break;
			}
		}
		if (other >= manifest->count) {
			reason = GTA4L_EMMC_BLOCK_VERIFY_REASON_MANIFEST;
			ok = false;
			break;
		}
		if (!verifyRange(&gta4l_verified_window[index].view,
		    media, &manifest->window[other], 0u,
		    GTA4L_EMMC_BLOCK_WINDOWS_HEADER_BYTES,
		    &verified, &failBlock) ||
		    !verifyRange(&gta4l_verified_window[index].view,
		    media, &manifest->window[other],
		    manifest->window[other].size -
		    GTA4L_EMMC_BLOCK_WINDOWS_HEADER_BYTES,
		    manifest->window[other].size, &verified,
		    &failBlock)) {
			reason = GTA4L_EMMC_BLOCK_VERIFY_REASON_BLOCK;
			ok = false;
		}
	}
	edgeTicks += gta4l_emmc_platform_counter() - edgeStart;
	{
		uint64_t ticks = gta4l_emmc_platform_counter() -
		    verifyStart;

		verifyMs = gta4l_verify_ms(ticks, verifyHz);
		loadMs = gta4l_verify_ms(loadTicks, verifyHz);
		hashMs = gta4l_verify_ms(hashTicks, verifyHz);
		openMs = gta4l_verify_ms(openTicks, verifyHz);
		edgeMs = gta4l_verify_ms(edgeTicks, verifyHz);
	}
	if (ok && (verifyMs > GTA4L_EMMC_BLOCK_VERIFY_BUDGET_MS)) {
		reason = GTA4L_EMMC_BLOCK_VERIFY_REASON_BUDGET;
		ok = false;
	}
#else
	(void)media;
	(void)manifest;
	reason = GTA4L_EMMC_BLOCK_VERIFY_REASON_MANIFEST;
	ok = false;
#endif
#if GTA4L_EMMC_BLOCK_VERIFY_BUILT
	if (!ok) {
		gta4l_verified_reset();
	}
#endif
	IOLockLock(reportLock);
	report.verify = 1u;
	report.verify_valid = ok ? 1u : 0u;
	report.verify_reason = reason;
	report.verify_os = openedOs;
	report.verify_systemos = openedSystemos;
	report.verify_blocks = verified;
	report.verify_ms = verifyMs;
	report.verify_load_ms = loadMs;
	report.verify_hash_ms = hashMs;
	report.verify_open_ms = openMs;
	report.verify_edge_ms = edgeMs;
	if (dmaReadFailed) {
		report.dma = 1u;
		report.dma_mode = GTA4L_EMMC_BLOCK_DMA_MODE_ADMA2_32;
		report.dma_smmu = report.smmu_decision;
		report.dma_fails = dmaFails;
	}
	report.verify_fail_block = failBlock;
	report.verify_fail_object = failObject;
	report.verify_fail_offset = failOffset;
	report.verify_fail_length = failLength;
	report.verify_fail_status = failStatus;
	report.verify_fail_actual = failActual;
	memcpy(report.verify_os_sha384, osSha, sizeof(osSha));
	memcpy(report.verify_systemos_sha384, systemosSha,
	    sizeof(systemosSha));
	IOLockUnlock(reportLock);
	return ok;
}

bool
Gta4lEmmcBlock::runBulk()
{
	struct gta4l_emmc_bulk_result result;
	struct gta4l_emmc_bulk_sha_ctx sha;
	uint64_t windowBlock = 0;
	uint64_t byteOffset;
	uint64_t streamStart = 0;
	uint64_t streamTicks = 0;
	uint64_t caseStart = 0;
	uint64_t windowStart = 0;
	uint64_t windowTicks = 0;
	uint64_t shaStart = 0;
	uint64_t shaTicks = 0;
	uint32_t reason;
	uint32_t stage = GTA4L_EMMC_BLOCK_BULK_STAGE_NONE;
	int32_t failStatus = 0;
	uint32_t failWindow = 0;
	uint32_t failOffset = 0;
	uint32_t chunk;
	uint32_t window;
	uint32_t passed = 0;
	uint32_t bytes = 0;
	uint32_t chunks = 0;
	uint32_t budget = 0;
	uint32_t cancel = 0;
	uint32_t published = 0;
	uint32_t hashed;
	uint32_t index;
	int referenceStatus;
	bool readOk;
	bool revertOk;
	bool streamHashed = false;
	bool useDma = false;
	bool heldOk = false;
	bool rereadOk = false;
	uint32_t idleMs = 0;
	uint32_t lastWindow = 0;
	uint8_t rereadDigest[32];
	uint32_t dmaStage = GTA4L_EMMC_BLOCK_DMA_STAGE_NONE;
	uint32_t dmaSkip = 0;
	uint64_t dmaStart = 0;
	const uint8_t *source = nullptr;
	uint8_t digest[32];

	bzero(digest, sizeof(digest));
	bzero(rereadDigest, sizeof(rereadDigest));
	bzero(&result, sizeof(result));
	widthholdWhole = nullptr;
	widthholdBoot = nullptr;
	widthholdClient = nullptr;
	widthholdBootOpen = false;
	bulkClient = nullptr;
	bulkReference = nullptr;
	bulkReadStart = 0;
	IOLockLock(reportLock);
	bulkActive = false;
	bulkInFlight = false;
	bulkObservedSubrequests = 0;
	bulkObservedBlocks = 0;
	bulkObservedMax = 0;
	bulkObservedOrder = 0;
	bulkObservedForeign = 0;
	report.speed_req = 0;
	report.speed_fails = 0;
	report.speed_cancel = 0;
	report.speed_budget = 0;
	report.speed_partial = 0;
	report.speed_pub = 0;
	report.speed_partdiag = 0;
	report.speed_bytes1 = 0;
	report.speed_ticks1 = 0;
	report.speed_bytes2 = 0;
	report.speed_ticks2 = 0;
	report.speed_hz = (uint32_t)gta4l_emmc_platform_counter_hz();
	bzero(report.speed_dig1, sizeof(report.speed_dig1));
	bzero(report.speed_dig2, sizeof(report.speed_dig2));
	report.speedio_req = 0;
	report.speedio_blk = 0;
	report.speedio_inh = 0;
	report.speedio_cmd = 0;
	report.speedio_dat = 0;
	report.speedio_stop = 0;
	report.speedio_core = 0;
	report.speedio_bus = 0;
	report.speedio_io = 0;
	report.speedio_win = 0;
	report.bulkio_brr = 0;
	report.bulkio_drain = 0;
	report.bulkio_cal = 0;
	report.bulkio_polls = 0;
	report.bulkio_delays = 0;
	report.bulkio_sha = 0;
	report.bulkio_sha_provider = 0;
	report.bulkio_host_control = 0;
	report.bulkio_clock_control = 0;
	report.bulkio_present = 0;
	report.bulkio_caps0 = 0;
	report.bulkio_caps1 = 0;
	report.bulkio_dll_config = 0;
	report.bulkio_dll_status = 0;
	report.bulkio_vendor_spec = 0;
	report.bulkio_vendor_spec3 = 0;
	report.bulkio_rcg_cfg = 0;
	report.bulkio_rcg_m = 0;
	report.bulkio_rcg_n = 0;
	report.bulkio_rcg_d = 0;
	report.bulk = 1u;
	report.bulk_region = GTA4L_EMMC_BLOCK_BULK_REGION_BYTES;
	report.bulk_chunks = 0u;
	report.bulk_bytes = 0u;
	report.bulk_windows = GTA4L_EMMC_BLOCK_BULK_WINDOWS;
	report.bulk_wpass = 0u;
	report.bulk_wfail = 0u;
	report.bulk_woffset = 0u;
	report.bulk_seed = GTA4L_EMMC_BLOCK_BULK_SEED;
	report.bulk_fail_stage = GTA4L_EMMC_BLOCK_BULK_STAGE_NONE;
	report.bulk_fail_status = 0;
	report.bulk_cancel = 0u;
	report.bulk_budget = 0u;
	report.bulk_ticks = 0u;
	report.bulk_hz = gta4l_emmc_platform_counter_hz();
	bzero(report.bulk_digest, sizeof(report.bulk_digest));
	report.smmu = 0u;
	report.smmu_stage = GTA4L_EMMC_BLOCK_SMMU_STAGE_NONE;
	report.smmu_scr0 = 0u;
	report.smmu_id0 = 0u;
	report.smmu_nsmrg = 0u;
	report.smmu_index = 0xffffffffu;
	report.smmu_smr = 0u;
	report.smmu_s2cr = 0u;
	report.smmu_cb = 0u;
	report.smmu_decision = GTA4L_EMMC_BLOCK_SMMU_DECISION_NONE;
	report.dma = 0u;
	report.dma_mode = 0u;
	report.dma_smmu = GTA4L_EMMC_BLOCK_SMMU_DECISION_NONE;
	report.dma_cmp_pass = 0u;
	report.dma_cmp_total = 0u;
	report.dma_canary = 0u;
	report.dma_poison = 0u;
	report.dma_chunks = 0u;
	report.dma_bytes = 0u;
	report.dma_requests = 0u;
	report.dma_blocks = 0u;
	report.dma_ticks = 0u;
	report.dma_dat = 0u;
	report.dma_fails = 0u;
	report.dma_stage = GTA4L_EMMC_BLOCK_DMA_STAGE_NONE;
	report.dma_ast = 0u;
	report.dma_aaddr = 0u;
	report.dma_desc = 0xffffffffu;
	report.dma_budget = 0u;
	report.dma_skip = 0u;
	dmaCmpPass = 0;
	dmaCmpTotal = 0;
	dmaChunks = 0;
	dmaBytes = 0;
	dmaFails = 0;
	dmaBudget = 0;
	dmaTicks = 0;
	dmaDat = 0;
	dmaRequests = 0;
	dmaBlocks = 0;
	dmaEnabled = false;
	IOLockUnlock(reportLock);
	/* B10.2: the read-only SMMU state gate runs before any DMA or card
	 * stream work. B10.2 only reports the verdict; B10.3 consumes the
	 * return value to skip DMA on fault/translate/map-fail. */
	(void)runSmmuGate();
	if (dmaMode &&
	    (report.smmu_decision !=
	    GTA4L_EMMC_BLOCK_SMMU_DECISION_BYPASS) &&
	    (report.smmu_decision !=
	    GTA4L_EMMC_BLOCK_SMMU_DECISION_CB_OFF)) {
		dmaSkip = 1;
	}
	speedTimingActive = false;
	speedCoreTicks = 0;
	speedBusTicks = 0;
	speedIoTicks = 0;
	host.timing_inhibit_ticks = 0;
	host.timing_command_ticks = 0;
	host.timing_data_ticks = 0;
	host.timing_stop_ticks = 0;
	host.timing_requests = 0;
	host.timing_blocks = 0;
	host.timing_brr_wait_ticks = 0;
	host.timing_drain_ticks = 0;
	host.timing_polls = 0;
	host.timing_delays = 0;
	host.drain_cal_ticks = 0;
	host.diag_valid = 0;
	host.timing_capture = 0;

	if (reportCancel) {
		cancel = 1;
		stage = GTA4L_EMMC_BLOCK_BULK_STAGE_CANCEL;
	} else {
		reason = widthholdDiscoverMedia();
		if (reason == GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE) {
			published = 1;
		} else if (reason ==
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_CANCEL) {
			cancel = 1;
			stage = GTA4L_EMMC_BLOCK_BULK_STAGE_CANCEL;
		} else if (reason ==
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_MEDIA) {
			stage = GTA4L_EMMC_BLOCK_BULK_STAGE_MEDIA;
			failStatus = (int32_t)reason;
		} else if (reason ==
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_PART) {
			stage = GTA4L_EMMC_BLOCK_BULK_STAGE_PART;
			failStatus = (int32_t)reason;
		} else if (reason !=
		    GTA4L_EMMC_BLOCK_WIDTHHOLD_REASON_NONE) {
			stage = GTA4L_EMMC_BLOCK_BULK_STAGE_MEDIA;
			failStatus = (int32_t)reason;
		}
	}

	if (stage == GTA4L_EMMC_BLOCK_BULK_STAGE_NONE) {
		bulkClient = new Gta4lEmmcBulkClient();
		if ((bulkClient == nullptr) || !bulkClient->init() ||
		    !bulkClient->allocate(
		    GTA4L_EMMC_BLOCK_BULK_CHUNK_BYTES)) {
			stage = GTA4L_EMMC_BLOCK_BULK_STAGE_ALLOC;
		} else if (!widthholdBoot->open(bulkClient, 0,
		    kIOStorageAccessReader)) {
			stage = GTA4L_EMMC_BLOCK_BULK_STAGE_OPEN;
		} else {
			widthholdBootOpen = true;
			bulkReference = (uint8_t *)IOMallocContiguous(
			    GTA4L_EMMC_BLOCK_BULK_WINDOW_BYTES,
			    PAGE_SIZE, nullptr);
			if (bulkReference == nullptr) {
				stage =
				    GTA4L_EMMC_BLOCK_BULK_STAGE_ALLOC;
			}
		}
	}

	if ((stage == GTA4L_EMMC_BLOCK_BULK_STAGE_NONE) && dmaMode &&
	    (dmaSkip == 0u) && !slowMode) {
		dmaStart = gta4l_emmc_platform_counter();
		if (!dmaAllocate()) {
			stage = GTA4L_EMMC_BLOCK_BULK_STAGE_DMA;
			dmaStage = GTA4L_EMMC_BLOCK_DMA_STAGE_ALLOC;
		} else if (!dmaCompare()) {
			stage = GTA4L_EMMC_BLOCK_BULK_STAGE_DMA;
			dmaStage = (report.dma_stage !=
			    GTA4L_EMMC_BLOCK_DMA_STAGE_NONE) ?
			    report.dma_stage :
			    GTA4L_EMMC_BLOCK_DMA_STAGE_COMPARE;
		} else {
			useDma = true;
			/* Re-read the bank and global fault registers after
			 * the comparison window, before the stream. */
			if (!runSmmuPostDma()) {
				dmaStage =
				    GTA4L_EMMC_BLOCK_DMA_STAGE_SMMU;
				stage =
				    GTA4L_EMMC_BLOCK_BULK_STAGE_SMMU;
				dmaFails++;
			} else {
				/* The comparison qualified the bounce path.
				 * From here every eligible multi-block read,
				 * including the stream and windows below,
				 * goes through the block-stack read path. */
				IOLockLock(gate);
				dmaEnabled = true;
				IOLockUnlock(gate);
			}
		}
	}
	if ((stage == GTA4L_EMMC_BLOCK_BULK_STAGE_NONE) && !slowMode) {
		speedTimingActive = true;
		host.timing_capture = 1;
		gta4l_emmc_capture_diag_regs(&host);
		streamStart = gta4l_emmc_platform_counter();
		bulkReadStart = streamStart;
		gta4l_emmc_bulk_sha_init(&sha);
		streamHashed = true;
		gta4l_emmc_deadline_arm(&host,
		    GTA4L_EMMC_BLOCK_BULK_TOTAL_BUDGET_MS);
		for (chunk = 0;
		    chunk < GTA4L_EMMC_BLOCK_BULK_CHUNKS; chunk++) {
			if (reportCancel) {
				cancel = 1;
				stage =
				    GTA4L_EMMC_BLOCK_BULK_STAGE_CANCEL;
				break;
			}
			if (bulkElapsedMs() >=
			    GTA4L_EMMC_BLOCK_BULK_STREAM_BUDGET_MS) {
				budget = 1;
				stage =
				    GTA4L_EMMC_BLOCK_BULK_STAGE_BUDGET;
				break;
			}
			byteOffset = (uint64_t)chunk *
			    GTA4L_EMMC_BLOCK_BULK_CHUNK_BYTES;
			caseStart = gta4l_emmc_platform_counter();
			readOk = bulkRead(widthholdBoot,
			    GTA4L_EMMC_BLOCK_WIDTHHOLD_LBA +
			    ((uint64_t)chunk *
			    GTA4L_EMMC_BLOCK_BULK_CHUNK_BLOCKS),
			    byteOffset,
			    GTA4L_EMMC_BLOCK_BULK_CHUNK_BYTES,
			    GTA4L_EMMC_BLOCK_BULK_CHUNK_BLOCKS,
			    GTA4L_EMMC_BLOCK_BULK_TAG, &result);
			source = bulkClient->data();
			hashed = (result.actual >
			    GTA4L_EMMC_BLOCK_BULK_CHUNK_BYTES) ?
			    GTA4L_EMMC_BLOCK_BULK_CHUNK_BYTES :
			    (uint32_t)result.actual;
			speedIoTicks +=
			    gta4l_emmc_platform_counter() - caseStart;
			if (!readOk && useDma &&
			    (report.dma_stage !=
			    GTA4L_EMMC_BLOCK_DMA_STAGE_NONE)) {
				dmaStage = report.dma_stage;
				stage = GTA4L_EMMC_BLOCK_BULK_STAGE_DMA;
				failStatus = 0;
				break;
			}
			shaStart = gta4l_emmc_platform_counter();
			gta4l_emmc_bulk_sha_update(&sha, source, hashed);
			shaTicks += gta4l_emmc_platform_counter() - shaStart;
			bytes += hashed;
			if (readOk) {
				chunks++;
			}
			IOLockLock(reportLock);
			report.bulk_chunks = chunks;
			report.bulk_bytes = bytes;
			IOLockUnlock(reportLock);
			if (!readOk) {
				failStatus = result.status;
				if (result.status != kIOReturnSuccess) {
					if (bulkElapsedMs() >=
					    GTA4L_EMMC_BLOCK_BULK_TOTAL_BUDGET_MS) {
						budget = 1;
						stage =
						    GTA4L_EMMC_BLOCK_BULK_STAGE_BUDGET;
					} else {
						stage =
						    GTA4L_EMMC_BLOCK_BULK_STAGE_READ;
					}
				} else if ((result.reason ==
				    GTA4L_EMMC_BLOCK_BULK_STAGE_SHORT) ||
				    (result.actual !=
				    (UInt64)GTA4L_EMMC_BLOCK_BULK_CHUNK_BYTES)) {
					stage =
					    GTA4L_EMMC_BLOCK_BULK_STAGE_SHORT;
				} else {
					stage = result.reason;
				}
				break;
			}
		}
		streamTicks =
		    gta4l_emmc_platform_counter() - streamStart;
		gta4l_emmc_bulk_sha_final(&sha, digest);
		report.bulkio_sha_provider =
		    gta4l_emmc_bulk_sha_is_libkern(&sha) ? 1u : 0u;
		/* Time one 512-byte-equivalent set of data-port reads with
		 * the FIFO idle. Only a clean stream or the controlled budget
		 * exit leaves a state where this is safe; a data error keeps
		 * the first failure and skips the calibration. */
		if ((stage == GTA4L_EMMC_BLOCK_BULK_STAGE_NONE) ||
		    (stage == GTA4L_EMMC_BLOCK_BULK_STAGE_BUDGET)) {
			(void)gta4l_emmc_calibrate_drain(&host,
			    GTA4L_EMMC_BLOCK_BYTES / 4u);
		}
	}

	if ((stage == GTA4L_EMMC_BLOCK_BULK_STAGE_NONE) && useDma) {
		/* A fault raised during the stream must stop the windows. */
		if (!runSmmuPostDma()) {
			dmaStage = GTA4L_EMMC_BLOCK_DMA_STAGE_SMMU;
			stage = GTA4L_EMMC_BLOCK_BULK_STAGE_SMMU;
			dmaFails++;
		}
	}

	if (stage == GTA4L_EMMC_BLOCK_BULK_STAGE_NONE) {
		if (slowMode) {
			/* Force-slow is a 1-bit/400 kHz PIO run: the stream is
			 * skipped, so arm the read-set budget here and start
			 * the timing capture for the window set. */
			speedTimingActive = true;
			host.timing_capture = 1;
			gta4l_emmc_capture_diag_regs(&host);
			bulkReadStart = gta4l_emmc_platform_counter();
			gta4l_emmc_deadline_arm(&host,
			    GTA4L_EMMC_BLOCK_BULK_TOTAL_BUDGET_MS);
		}
		windowStart = gta4l_emmc_platform_counter();
		for (window = 0;
		    window < GTA4L_EMMC_BLOCK_BULK_WINDOWS; window++) {
			if (reportCancel) {
				cancel = 1;
				stage =
				    GTA4L_EMMC_BLOCK_BULK_STAGE_CANCEL;
				break;
			}
			if (bulkElapsedMs() >=
			    GTA4L_EMMC_BLOCK_BULK_TOTAL_BUDGET_MS) {
				budget = 1;
				stage =
				    GTA4L_EMMC_BLOCK_BULK_STAGE_BUDGET;
				break;
			}
			if (gta4l_emmc_block_bulk_window(window,
			    &windowBlock) != 0) {
				stage =
				    GTA4L_EMMC_BLOCK_BULK_STAGE_SHAPE;
				failWindow = window + 1u;
				failOffset = (uint32_t)windowBlock;
				break;
			}
			referenceStatus = 0;
			IOLockLock(gate);
			for (index = 0;
			    index < GTA4L_EMMC_BLOCK_BULK_WINDOW_BLOCKS;
			    index++) {
				referenceStatus =
				    gta4l_emmc_read_block(&host,
				    GTA4L_EMMC_BLOCK_WIDTHHOLD_LBA +
				    windowBlock + index,
				    bulkReference +
				    ((uint64_t)index *
				    GTA4L_EMMC_BLOCK_BYTES));
				if (referenceStatus != 0) {
					break;
				}
			}
			IOLockUnlock(gate);
			if (referenceStatus != 0) {
				if ((referenceStatus ==
				    GTA4L_EMMC_ERR_DEADLINE) ||
				    (bulkElapsedMs() >=
				    GTA4L_EMMC_BLOCK_BULK_TOTAL_BUDGET_MS)) {
					budget = 1;
					stage =
					    GTA4L_EMMC_BLOCK_BULK_STAGE_BUDGET;
				} else {
					stage =
					    GTA4L_EMMC_BLOCK_BULK_STAGE_WINDOW;
				}
				failStatus = referenceStatus;
				failWindow = window + 1u;
				failOffset = (uint32_t)windowBlock;
				break;
			}
			byteOffset = windowBlock *
			    GTA4L_EMMC_BLOCK_BYTES;
			caseStart = gta4l_emmc_platform_counter();
			readOk = bulkRead(widthholdBoot,
			    GTA4L_EMMC_BLOCK_WIDTHHOLD_LBA +
			    windowBlock, byteOffset,
			    GTA4L_EMMC_BLOCK_BULK_WINDOW_BYTES,
			    GTA4L_EMMC_BLOCK_BULK_WINDOW_BLOCKS,
			    GTA4L_EMMC_BLOCK_BULK_TAG + 1u, &result);
			speedIoTicks +=
			    gta4l_emmc_platform_counter() - caseStart;
			if (!readOk) {
				if (useDma &&
				    (report.dma_stage !=
				    GTA4L_EMMC_BLOCK_DMA_STAGE_NONE)) {
					dmaStage = report.dma_stage;
					stage =
					    GTA4L_EMMC_BLOCK_BULK_STAGE_DMA;
					failStatus = 0;
				} else if ((result.status ==
				    GTA4L_EMMC_ERR_DEADLINE) ||
				    (bulkElapsedMs() >=
				    GTA4L_EMMC_BLOCK_BULK_TOTAL_BUDGET_MS)) {
					budget = 1;
					stage =
					    GTA4L_EMMC_BLOCK_BULK_STAGE_BUDGET;
					failStatus = result.status;
				} else {
					stage =
					    GTA4L_EMMC_BLOCK_BULK_STAGE_WINDOW;
					failStatus = result.status;
				}
				failWindow = window + 1u;
				failOffset = (uint32_t)windowBlock;
				break;
			}
			if (memcmp(bulkClient->data(), bulkReference,
			    GTA4L_EMMC_BLOCK_BULK_WINDOW_BYTES) != 0) {
				stage =
				    GTA4L_EMMC_BLOCK_BULK_STAGE_WINDOW;
				failStatus = 0;
				failWindow = window + 1u;
				failOffset = (uint32_t)windowBlock;
				break;
			}
			passed++;
		}
		windowTicks = gta4l_emmc_platform_counter() - windowStart;
	}

	if ((stage == GTA4L_EMMC_BLOCK_BULK_STAGE_NONE) && liveMode &&
	    !reportCancel) {
		/* S3a hold: keep the verified bus, idle about 5 s, then
		 * re-read the deterministic last window through the same
		 * path and compare it with the reference. Any failure here
		 * takes the existing verified revert below. */
		IOSleep(GTA4L_EMMC_BLOCK_LIVE_IDLE_MS);
		idleMs = GTA4L_EMMC_BLOCK_LIVE_IDLE_MS;
		if (reportCancel) {
			cancel = 1;
			stage = GTA4L_EMMC_BLOCK_BULK_STAGE_CANCEL;
		} else {
			lastWindow = GTA4L_EMMC_BLOCK_BULK_WINDOWS - 1u;
			if (gta4l_emmc_block_bulk_window(lastWindow,
			    &windowBlock) != 0) {
				stage =
				    GTA4L_EMMC_BLOCK_BULK_STAGE_SHAPE;
				failWindow = lastWindow + 1u;
				failOffset = (uint32_t)windowBlock;
			} else {
				bulkReadStart =
				    gta4l_emmc_platform_counter();
				gta4l_emmc_deadline_arm(&host,
				    GTA4L_EMMC_BLOCK_LIVE_REREAD_MS);
				readOk = bulkRead(widthholdBoot,
				    GTA4L_EMMC_BLOCK_WIDTHHOLD_LBA +
				    windowBlock,
				    windowBlock * GTA4L_EMMC_BLOCK_BYTES,
				    GTA4L_EMMC_BLOCK_BULK_WINDOW_BYTES,
				    GTA4L_EMMC_BLOCK_BULK_WINDOW_BLOCKS,
				    GTA4L_EMMC_BLOCK_BULK_TAG + 2u,
				    &result);
				if (!readOk) {
					if ((result.status ==
					    GTA4L_EMMC_ERR_DEADLINE) ||
					    (bulkElapsedMs() >=
					    GTA4L_EMMC_BLOCK_LIVE_REREAD_MS)) {
						budget = 1;
						stage =
						    GTA4L_EMMC_BLOCK_BULK_STAGE_BUDGET;
					} else {
						stage =
						    GTA4L_EMMC_BLOCK_BULK_STAGE_READ;
					}
					failStatus = result.status;
					failWindow = lastWindow + 1u;
					failOffset = (uint32_t)windowBlock;
				} else if (memcmp(bulkClient->data(),
				    bulkReference,
				    GTA4L_EMMC_BLOCK_BULK_WINDOW_BYTES) !=
				    0) {
					stage =
					    GTA4L_EMMC_BLOCK_BULK_STAGE_WINDOW;
					failStatus = 0;
					failWindow = lastWindow + 1u;
					failOffset = (uint32_t)windowBlock;
				} else {
					gta4l_emmc_block_sha256(
					    bulkClient->data(),
					    GTA4L_EMMC_BLOCK_BULK_WINDOW_BYTES,
					    rereadDigest);
					rereadOk = true;
				}
			}
		}
	}

	speedTimingActive = false;
	host.timing_capture = 0;
	if (dmaMode && !useDma) {
		/* A skipped or failed qualification never arms the stack DMA
		 * path, so the diagnostic buffers can go. A qualified run
		 * keeps them for later normal reads; free() releases them. */
		dmaRelease();
	}

	heldOk = liveMode &&
	    (stage == GTA4L_EMMC_BLOCK_BULK_STAGE_NONE) && !reportCancel;
	if (stage != GTA4L_EMMC_BLOCK_BULK_STAGE_NONE) {
		online = false;
	}
	gta4l_emmc_deadline_clear(&host);
	if (heldOk) {
		/* S3a held terminal: leave the card in HS/8-bit and issue no
		 * further card command. The panic report carries held=1 and
		 * the revert fields stay zero. */
		revertOk = true;
	} else if (slowMode) {
		/* Force-slow never switched timing or width, so there is
		 * nothing to revert and no baseline EXT_CSD was captured.
		 * Do not run the combined revert with a zeroed baseline. */
		revertOk = false;
		online = false;
		releaseBulkMedia();
	} else {
		revertOk = speedRecover();
		if (!revertOk) {
			online = false;
		}
		releaseBulkMedia();
	}

	IOLockLock(reportLock);
	report.bulk = 1u;
	report.bulk_chunks = chunks;
	report.bulk_bytes = bytes;
	report.bulk_ticks = streamTicks;
	report.bulk_wpass = passed;
	report.bulk_wfail = failWindow;
	report.bulk_woffset = failOffset;
	report.bulk_fail_stage = stage;
	report.bulk_fail_status = failStatus;
	report.bulk_cancel = cancel;
	report.bulk_budget = budget;
	report.speedio_req = (uint32_t)host.timing_requests;
	report.speedio_blk = (uint32_t)host.timing_blocks;
	report.speedio_inh = host.timing_inhibit_ticks;
	report.speedio_cmd = host.timing_command_ticks;
	report.speedio_dat = host.timing_data_ticks;
	report.speedio_stop = host.timing_stop_ticks;
	report.speedio_core = speedCoreTicks;
	report.speedio_bus = speedBusTicks;
	report.speedio_io = speedIoTicks;
	report.speedio_win = windowTicks;
	report.bulkio_brr = (uint32_t)host.timing_brr_wait_ticks;
	report.bulkio_drain = (uint32_t)host.timing_drain_ticks;
	report.bulkio_cal = (uint32_t)host.drain_cal_ticks;
	report.bulkio_polls = (uint32_t)host.timing_polls;
	report.bulkio_delays = (uint32_t)host.timing_delays;
	report.bulkio_sha = (uint32_t)shaTicks;
	report.bulkio_host_control = host.diag_host_control;
	report.bulkio_clock_control = host.diag_clock_control;
	report.bulkio_present = host.diag_present_state;
	report.bulkio_caps0 = host.diag_caps0;
	report.bulkio_caps1 = host.diag_caps1;
	report.bulkio_dll_config = host.diag_dll_config;
	report.bulkio_dll_status = host.diag_dll_status;
	report.bulkio_vendor_spec = host.diag_vendor_spec;
	report.bulkio_vendor_spec3 = host.diag_vendor_spec3;
	report.bulkio_rcg_cfg = host.diag_rcg_cfg;
	report.bulkio_rcg_m = host.diag_rcg_m;
	report.bulkio_rcg_n = host.diag_rcg_n;
	report.bulkio_rcg_d = host.diag_rcg_d;
	report.dma = (dmaMode && !slowMode) ? 1u : 0u;
	report.dma_mode = dmaMode ?
	    GTA4L_EMMC_BLOCK_DMA_MODE_ADMA2_32 : 0u;
	report.dma_smmu = report.smmu_decision;
	report.dma_cmp_pass = dmaCmpPass;
	report.dma_cmp_total = dmaCmpTotal;
	report.dma_canary = (dmaCmpTotal != 0u) ? 1u : 0u;
	report.dma_poison = (dmaCmpTotal != 0u) ? 1u : 0u;
	report.dma_chunks = useDma ? chunks : 0u;
	report.dma_bytes = useDma ? bytes : 0u;
	report.dma_requests = (uint32_t)dmaRequests;
	report.dma_blocks = (uint32_t)dmaBlocks;
	report.dma_ticks = (dmaStart != 0u) ?
	    gta4l_emmc_platform_counter() - dmaStart : 0u;
	report.dma_dat = dmaDat;
	report.dma_fails = dmaFails;
	if (dmaStage != GTA4L_EMMC_BLOCK_DMA_STAGE_NONE) {
		report.dma_stage = dmaStage;
	}
	report.dma_budget = (dmaMode && (budget != 0u)) ? 1u : 0u;
	report.dma_skip = dmaSkip;
	report.live = liveMode ? 1u : 0u;
	report.live_mode = slowMode ?
	    GTA4L_EMMC_BLOCK_LIVE_MODE_SLOW :
	    GTA4L_EMMC_BLOCK_LIVE_MODE_HELD;
	report.live_held = heldOk ? 1u : 0u;
	report.live_degraded = 0u;
	report.live_online = online ? 1u : 0u;
	report.live_errors = liveErrors;
	report.live_recoveries = liveRecoveries;
	report.live_notified = liveNotified;
	report.live_bytes = slowMode ? 0u : (uint64_t)bytes;
	memcpy(report.live_digest, digest, sizeof(report.live_digest));
	report.live_idle_ms = idleMs;
	report.live_reread = rereadOk ? 1u : 0u;
	memcpy(report.live_reread_digest, rereadDigest,
	    sizeof(report.live_reread_digest));
	report.live_revert = (!heldOk && (report.speed_revert != 0u)) ?
	    1u : 0u;
	report.live_rverified = (!heldOk &&
	    (report.speed_rverified != 0u)) ? 1u : 0u;
	report.live_rclk = heldOk ? 0u : report.speed_rclk;
	report.live_budget = budget;
	report.live_fail_stage = stage;
	report.live_fail_status = failStatus;
	report.live_fail_window = failWindow;
	report.live_fail_offset = failOffset;
	report.speed_pub = published;
	report.speed_partdiag = report.widthhold_partdiag;
	if (streamHashed) {
		memcpy(report.bulk_digest, digest,
		    sizeof(report.bulk_digest));
	}
	IOLockUnlock(reportLock);

	if ((stage != GTA4L_EMMC_BLOCK_BULK_STAGE_NONE) ||
	    !revertOk) {
		notifyOfflineOnce();
	}
	if (speedGateTimedOut) {
		panicWithReportNoGate();
	} else {
		panicWithReport();
	}
	return (stage == GTA4L_EMMC_BLOCK_BULK_STAGE_NONE) && revertOk;
}

void
Gta4lEmmcBlock::runPartitionComparison()
{
	uint32_t wholeCount = 0;
	uint32_t waited = 0;
	uint32_t status;
	uint64_t entryLba;
	uint32_t slots;
	uint32_t arrayBlocks;
	uint32_t offset;
	uint32_t chunk;
	uint32_t prop;
	uint32_t nested;
	uint32_t nestedSeen = 0;
	uint32_t propSeen = 0;
	uint32_t count = 0;
	uint32_t previousCount = 0;
	uint32_t samples = 0;
	uint32_t changes = 0;
	uint32_t stable = 0;
	uint32_t stableMs = 0;
	uint32_t lastChangeMs = 0;
	uint32_t elapsed = 0;
	uint32_t timedOut = 0;
	uint32_t match = 0;
	uint32_t missing = 0;
	uint32_t extra = 0;
	uint32_t dup = 0;
	uint32_t changed;
	uint32_t complete;
	uint32_t reason;
	uint64_t wholeSize;
	OSBoolean *writableProperty;
	OSString *contentProperty;
	uint8_t *const partmapArray = partmapScratch->array;
	struct gta4l_emmc_block_gpt &partmapGpt = partmapScratch->gpt;
	struct gta4l_emmc_block_gpt &partmapBackup = partmapScratch->backup;
	struct gta4l_emmc_block_partmap_media
	    (&partmapMedia)[GTA4L_EMMC_BLOCK_PARTMAP_MAX_MEDIA] =
	    partmapScratch->media;
	struct gta4l_emmc_block_partmap_media
	    (&partmapPrevious)[GTA4L_EMMC_BLOCK_PARTMAP_MAX_MEDIA] =
	    partmapScratch->previous;

	bzero(&partmapGpt, sizeof(partmapGpt));
	bzero(&partmapBackup, sizeof(partmapBackup));
	bzero(partmapMedia, sizeof(partmapMedia));
	bzero(partmapPrevious, sizeof(partmapPrevious));
	bzero(partmapPmbr, sizeof(partmapPmbr));
	bzero(partmapHeader, sizeof(partmapHeader));
	partmapWhole = nullptr;
	partmapScheme = nullptr;
	partmapWholeOpen = false;

	report.partmap = 1;
	report.partmap_deadline_ms = GTA4L_EMMC_BLOCK_PARTMAP_DEADLINE_MS;
	report.partmap_complete = 0;
	report.partmap_reason = GTA4L_EMMC_BLOCK_PARTMAP_REASON_MEDIA;

	while (waited < GTA4L_EMMC_BLOCK_MEDIA_WAIT_MS) {
		if (reportCancel) {
			partmapReportCancel();
			return;
		}
		partmapWhole = findExactWholeMedia(&wholeCount);
		if (wholeCount > 1u) {
			partmapReportFailure(
			    GTA4L_EMMC_BLOCK_PARTMAP_REASON_MEDIA);
			return;
		}
		if ((partmapWhole != nullptr) && (wholeCount == 1u)) {
			break;
		}
		if (partmapWhole != nullptr) {
			partmapWhole->release();
			partmapWhole = nullptr;
		}
		IOSleep(GTA4L_EMMC_BLOCK_MEDIA_STEP_MS);
		waited += GTA4L_EMMC_BLOCK_MEDIA_STEP_MS;
	}
	if (partmapWhole == nullptr) {
		partmapReportFailure(GTA4L_EMMC_BLOCK_PARTMAP_REASON_MEDIA);
		return;
	}

	wholeSize = (uint64_t)capacityBlocks * GTA4L_EMMC_BLOCK_BYTES;
	writableProperty = OSDynamicCast(OSBoolean,
	    partmapWhole->getProperty(kIOMediaWritableKey));
	contentProperty = OSDynamicCast(OSString,
	    partmapWhole->getProperty(kIOMediaContentKey));
	report.media_valid = 1;
	report.whole = 1;
	report.base = 0;
	report.size = wholeSize;
	report.writable = ((writableProperty != nullptr) &&
	    writableProperty->getValue()) ? 1u : 0u;
	copyContent(mediaContent, (contentProperty != nullptr) ?
	    contentProperty->getCStringNoCopy() : nullptr);
	report.content = mediaContent;

	partmapScheme = findGuidScheme(partmapWhole);
	if (partmapScheme == nullptr) {
		partmapReportFailure(GTA4L_EMMC_BLOCK_PARTMAP_REASON_MEDIA);
		return;
	}
	if (!partmapWhole->open(this, 0, kIOStorageAccessReader)) {
		partmapReportFailure(GTA4L_EMMC_BLOCK_PARTMAP_REASON_MEDIA);
		return;
	}
	partmapWholeOpen = true;

	partmapReadStart = gta4l_emmc_platform_counter();
	status = readPartmapSectors(partmapWhole, 0, 1, partmapPmbr);
	if (status != 0) {
		partmapHandleRead(status);
		return;
	}
	status = readPartmapSectors(partmapWhole, 1, 1, partmapHeader);
	if (status != 0) {
		partmapHandleRead(status);
		return;
	}
	if (gta4l_emmc_block_gpt_geometry(partmapHeader, capacityBlocks, 1,
	    &entryLba, &slots) == 0) {
		partmapReportFailure(
		    GTA4L_EMMC_BLOCK_PARTMAP_REASON_HEADER);
		return;
	}
	arrayBlocks = ((slots * 128u) + 511u) / 512u;
	for (offset = 0; offset < arrayBlocks;
	    offset += GTA4L_EMMC_BLOCK_PARTMAP_CHUNK_BLOCKS) {
		chunk = arrayBlocks - offset;
		if (chunk > GTA4L_EMMC_BLOCK_PARTMAP_CHUNK_BLOCKS) {
			chunk = GTA4L_EMMC_BLOCK_PARTMAP_CHUNK_BLOCKS;
		}
		status = readPartmapSectors(partmapWhole,
		    (uint64_t)entryLba + offset, chunk,
		    partmapArray + (offset * GTA4L_EMMC_BLOCK_BYTES));
		if (status != 0) {
			partmapHandleRead(status);
			return;
		}
	}
	if (gta4l_emmc_block_gpt_primary(partmapPmbr, partmapHeader,
	    partmapArray, capacityBlocks, &partmapGpt) == 0) {
		partmapPublishGpt();
		partmapReportFailure(partmapGpt.reason);
		return;
	}
	partmapPublishGpt();

	status = readPartmapSectors(partmapWhole,
	    (uint64_t)capacityBlocks - 1u, 1, partmapHeader);
	if (status != 0) {
		partmapHandleRead(status);
		return;
	}
	if (gta4l_emmc_block_gpt_geometry(partmapHeader, capacityBlocks, 0,
	    &entryLba, &slots) == 0) {
		partmapReportFailure(
		    GTA4L_EMMC_BLOCK_PARTMAP_REASON_BACKUP_HEADER);
		return;
	}
	arrayBlocks = ((slots * 128u) + 511u) / 512u;
	for (offset = 0; offset < arrayBlocks;
	    offset += GTA4L_EMMC_BLOCK_PARTMAP_CHUNK_BLOCKS) {
		chunk = arrayBlocks - offset;
		if (chunk > GTA4L_EMMC_BLOCK_PARTMAP_CHUNK_BLOCKS) {
			chunk = GTA4L_EMMC_BLOCK_PARTMAP_CHUNK_BLOCKS;
		}
		status = readPartmapSectors(partmapWhole,
		    (uint64_t)entryLba + offset, chunk,
		    partmapArray + (offset * GTA4L_EMMC_BLOCK_BYTES));
		if (status != 0) {
			partmapHandleRead(status);
			return;
		}
	}
	if (gta4l_emmc_block_gpt_backup(partmapHeader, partmapArray,
	    capacityBlocks, &partmapGpt, &partmapBackup) == 0) {
		partmapPublishGpt();
		partmapReportFailure(partmapGpt.reason);
		return;
	}
	partmapPublishGpt();
	closePartmapWhole();
	IOLockLock(reportLock);
	report.partmap_gpt = 1;
	report.partmap_reason = GTA4L_EMMC_BLOCK_PARTMAP_REASON_NONE;
	IOLockUnlock(reportLock);

	for (;;) {
		if (reportCancel) {
			partmapReportCancel();
			return;
		}
		prop = 0;
		nested = 0;
		count = snapshotPartitionMedia(partmapScheme, partmapWhole,
		    &prop, &nested);
		samples++;
		if (nested != 0) {
			nestedSeen = 1;
		}
		if (prop != 0) {
			propSeen = prop;
			IOLockLock(reportLock);
			report.partmap_prop = propSeen;
			report.partmap_nested = nestedSeen;
			report.partmap_media = count;
			report.partmap_samples = samples;
			IOLockUnlock(reportLock);
			partmapReportFailure(
			    GTA4L_EMMC_BLOCK_PARTMAP_REASON_MEDIA);
			return;
		}
		match = gta4l_emmc_block_partmap_compare(&partmapGpt,
		    partmapMedia, count, &missing, &extra, &dup);
		changed = (samples == 1u) ||
		    (count != previousCount) ||
		    (memcmp(partmapMedia, partmapPrevious,
		    (size_t)count *
		    sizeof(struct gta4l_emmc_block_partmap_media)) != 0);
		if (changed != 0) {
			if (samples > 1u) {
				changes++;
			}
			lastChangeMs = elapsed;
			previousCount = count;
			if (count != 0) {
				memcpy(partmapPrevious, partmapMedia,
				    (size_t)count *
				    sizeof(struct
				    gta4l_emmc_block_partmap_media));
			}
		}
		stableMs = elapsed - lastChangeMs;
		stable = (stableMs >=
		    GTA4L_EMMC_BLOCK_PARTMAP_STABLE_MS) ? 1u : 0u;
		IOLockLock(reportLock);
		report.partmap_media = count;
		report.partmap_match = match;
		report.partmap_missing = missing;
		report.partmap_extra = extra;
		report.partmap_dup = dup;
		report.partmap_nested = nestedSeen;
		report.partmap_prop = propSeen;
		report.partmap_samples = samples;
		report.partmap_changes = changes;
		report.partmap_stable = stable;
		report.partmap_stable_ms = stableMs;
		report.partmap_timed_out = 0;
		IOLockUnlock(reportLock);
		if ((stable != 0) && (match != 0)) {
			break;
		}
		if (elapsed >= GTA4L_EMMC_BLOCK_PARTMAP_DEADLINE_MS) {
			if (stable == 0) {
				timedOut = 1;
				match = 0;
			}
			break;
		}
		IOSleep(GTA4L_EMMC_BLOCK_PARTMAP_STEP_MS);
		elapsed += GTA4L_EMMC_BLOCK_PARTMAP_STEP_MS;
		if (elapsed > GTA4L_EMMC_BLOCK_PARTMAP_DEADLINE_MS) {
			elapsed = GTA4L_EMMC_BLOCK_PARTMAP_DEADLINE_MS;
		}
	}

	if (timedOut != 0) {
		reason = GTA4L_EMMC_BLOCK_PARTMAP_REASON_CHANGING;
	} else if (match != 0) {
		reason = GTA4L_EMMC_BLOCK_PARTMAP_REASON_NONE;
	} else {
		reason = GTA4L_EMMC_BLOCK_PARTMAP_REASON_MISMATCH;
	}
	complete = ((report.partmap_gpt != 0) && (match != 0) &&
	    (stable != 0) && (timedOut == 0) &&
	    (report.partmap_budget == 0) && (report.partmap_cancel == 0) &&
	    (report.partmap_fails == 0) && (propSeen == 0) &&
	    (dup == 0) && (missing == 0) && (extra == 0) &&
	    (count == partmapGpt.used)) ? 1u : 0u;
	IOLockLock(reportLock);
	report.partmap_reason = reason;
	report.partmap_media = count;
	report.partmap_match = match;
	report.partmap_missing = missing;
	report.partmap_extra = extra;
	report.partmap_dup = dup;
	report.partmap_nested = nestedSeen;
	report.partmap_prop = propSeen;
	report.partmap_samples = samples;
	report.partmap_changes = changes;
	report.partmap_stable = stable;
	report.partmap_stable_ms = stableMs;
	report.partmap_timed_out = timedOut;
	report.partmap_complete = complete;
	IOLockUnlock(reportLock);
	releasePartmapMedia();
	panicWithReport();
}

#if !defined(GTA4L_EMMC_BLOCK_HOST_TEST)
extern "C" void gta4l_s5z26_probe_line(char *, size_t)
    __attribute__((weak_import));
#endif

void
Gta4lEmmcBlock::finishReport(bool wait)
{
	uint32_t length;

	if (!claimTerminal()) {
		return;
	}
	if (wait) {
		fillDriverReport();
	} else {
		/* The width gate timed out because another request still
		 * owns it. Never block the terminal report on that gate:
		 * take the bounded try-lock snapshot instead. */
		(void)snapshotReport(&report, false);
	}
	/* Reporting is complete only after the coherent snapshot has been
	 * taken. The watchdog defers while this terminal owner is active. */
	reportDone = true;
	if (reportBuffer == nullptr) {
		panic("GTA4L-EMMC P5 REPORT: no report buffer");
		return;
	}
	length = gta4l_emmc_block_report_format(reportBuffer,
	    GTA4L_EMMC_BLOCK_REPORT_BYTES, &report);
	if (length == 0) {
		panic("GTA4L-EMMC P5 REPORT: format failed");
		return;
	}
#if defined(GTA4L_EMMC_BLOCK_HOST_TEST)
	panic("%s", reportBuffer);
#else
	{
		/* S5z29: the timer/CPU line rides along with the eMMC report so
		 * an early storage stop still shows ti=/n=/g=/tv=. */
		char timer[320] = "-";
		char speed[192] = "-";
		if (gta4l_s5z26_probe_line != NULL) {
			gta4l_s5z26_probe_line(timer, sizeof(timer));
		}
		snprintf(speed, sizeof(speed),
		    "gta4l s5z29: fst=%u frc=%d hss=%x "
		    "hf=%u/%u/%x/%x/%x/%u",
		    report.speed_fail_stage, report.speed_fail_status,
		    (unsigned int)speedHs.switch_status,
		    speedFailValid, speedFailIndex,
		    speedFailError, speedFailNormal, speedFailPresent,
		    speedFailStep);
		panic("%s\n%s\n%s", reportBuffer, speed, timer);
	}
#endif
}

void
Gta4lEmmcBlock::panicWithReport()
{
	finishReport(true);
}

void
Gta4lEmmcBlock::panicWithReportNoGate()
{
	finishReport(false);
}

void
Gta4lEmmcBlock::notifyOfflineOnce()
{
	bool send = false;

	/* Terminal decommission for the bounded widthpub mode. The report
	 * thread calls this after it has released the controller gate and
	 * the media client and quiesced the in-flight request; a failing
	 * case completion also calls it so the async read path's per-request
	 * offline transition shares the latch instead of messaging directly.
	 * Neither caller holds `gate` here, and the latch is taken under
	 * `reportLock` only. The absent-token 1-bit path and the widthhold
	 * path keep their prior behavior, and the shared latch suppresses a
	 * duplicate notification when both callers race. */
	if (!widthpubMode && !speedMode && !bulkMode && !rootMode) {
		return;
	}
	IOLockLock(reportLock);
	if (!offlineNotified) {
		offlineNotified = true;
		send = true;
	}
	IOLockUnlock(reportLock);
	if (send) {
		messageClients(kIOMessageMediaStateHasChanged,
		    (void *)(uintptr_t)kIOMediaStateOffline);
	}
}

bool
Gta4lEmmcBlock::readQualificationReference()
{
	uint32_t index;

	qualReferenceValid = false;
	IOLockLock(gate);
	for (index = 0; index < GTA4L_EMMC_BLOCK_QUAL_REF_BLOCKS; index++) {
		if (gta4l_emmc_read_block(&host,
		    (uint64_t)GTA4L_EMMC_BLOCK_QUAL_LBA + index,
		    qualReference + (index * GTA4L_EMMC_BLOCK_BYTES)) != 0) {
			IOLockUnlock(gate);
			return false;
		}
	}
	IOLockUnlock(gate);
	qualReferenceValid = true;
	return true;
}

void
Gta4lEmmcBlock::qualifyMediaRead(IOMedia *media, uint32_t blocks,
    struct qual_result *out)
{
	IOMemoryDescriptor *descriptor;
	struct qual_capture capture;
	UInt64 actual = 0;
	IOReturn status;
	uint32_t expected_bytes = blocks * GTA4L_EMMC_BLOCK_BYTES;
	uint32_t expected_cmd17;
	bool shape_ok;

	bzero(out, sizeof(*out));
	if (!qualReferenceValid) {
		out->reason = 1;
		return;
	}
	descriptor = IOMemoryDescriptor::withAddress(qualRead, expected_bytes,
	    kIODirectionIn);
	if (descriptor == nullptr) {
		out->reason = 2;
		return;
	}
	IOLockLock(gate);
	bzero(&qualCapture, sizeof(qualCapture));
	qualCapture.pending = true;
	qualCapture.block = GTA4L_EMMC_BLOCK_QUAL_LBA;
	qualCapture.nblks = blocks;
	qualCapture.bytes = expected_bytes;
	IOLockUnlock(gate);

	out->attempted = 1;
	/* media->read() re-enters the adapter, which takes the controller
	 * gate itself. Never hold the gate across this call. */
	status = media->read(this,
	    (UInt64)GTA4L_EMMC_BLOCK_QUAL_LBA * GTA4L_EMMC_BLOCK_BYTES,
	    descriptor, nullptr, &actual);
	descriptor->release();

	IOLockLock(gate);
	capture = qualCapture;
	bzero(&qualCapture, sizeof(qualCapture));
	IOLockUnlock(gate);

	out->bytes = (actual > 0xffffffffu) ? 0xffffffffu : (uint32_t)actual;
	out->matches = capture.matches;
	if (capture.mismatch_valid != 0) {
		out->mismatch_valid = 1;
		out->mismatch_offset = capture.mismatch_offset;
	}
	out->cmd18 = capture.cmd18;
	out->cmd17 = capture.cmd17;
	out->stops = capture.stops;
	out->stop_failures = capture.stop_failures;

	if (capture.ambiguous) {
		out->reason = 5;
		return;
	}
	if (!capture.captured) {
		out->reason = 2;
		return;
	}
	if ((status != kIOReturnSuccess) || (actual != expected_bytes) ||
	    (capture.result != GTA4L_EMMC_BLOCK_OK) ||
	    (capture.completed != expected_bytes) ||
	    (capture.copied != expected_bytes)) {
		out->reason = 2;
		return;
	}
	if ((capture.mismatch_valid != 0) ||
	    (capture.matches != expected_bytes)) {
		out->reason = 3;
		return;
	}
	expected_cmd17 = 0u;
	shape_ok = (capture.cmd18 == 1u) &&
	    (capture.cmd17 == expected_cmd17) &&
	    (capture.cmd18_blocks == blocks) &&
	    (capture.stops == 1u) &&
	    (capture.stop_failures == 0u) &&
	    (capture.last_stop_result == 0);
	if (!shape_ok) {
		out->reason = 4;
		return;
	}
	out->ok = 1;
	out->reason = 0;
}

void
Gta4lEmmcBlock::runPartitionObservation()
{
	uint32_t samples = 0;
	uint32_t first = 0;
	uint32_t firstMs = 0;
	uint32_t firstNz = 0;
	uint32_t firstNzMs = 0;
	uint32_t previous = 0;
	uint32_t final = 0;
	uint32_t finalMs = 0;
	uint32_t changes = 0;
	uint32_t lastChangeMs = 0;
	uint32_t stableMs = 0;
	uint32_t elapsed = 0;
	uint32_t count;
	uint32_t stable = 0;
	uint32_t timedOut = 0;
	uint32_t none = 0;
	uint32_t error = 0;

	/* Publish the observation state in one coherent snapshot. The
	 * watchdog copies these fields under the same lock. */
	IOLockLock(reportLock);
	report.part_obs = 1;
	report.part_obs_deadline_ms = GTA4L_EMMC_BLOCK_PART_OBSERVE_MS;
	report.part_obs_slots = report.part_expected;
	report.part_obs_complete = 0;
	report.part_error = 0;
	IOLockUnlock(reportLock);

	for (;;) {
		/* Observation cancellation is checked before each registry
		 * walk and after every report-thread sleep. */
		if (reportCancel) {
			reportDone = true;
			return;
		}
		count = countPartitions();
		samples++;
		if (report.part_error != 0) {
			/* Latch the first registry-walk failure and stop. */
			error = 1;
			report.stop = 15;
			break;
		}
		if (samples == 1u) {
			first = count;
			firstMs = elapsed;
		}
		if ((count != 0) && (firstNz == 0)) {
			firstNz = count;
			firstNzMs = elapsed;
		}
		if ((samples > 1u) && (count != previous)) {
			changes++;
			lastChangeMs = elapsed;
		}
		previous = count;
		final = count;
		finalMs = elapsed;
		stableMs = elapsed - lastChangeMs;
		stable = ((count != 0) &&
		    (stableMs >= GTA4L_EMMC_BLOCK_PART_STABLE_MS)) ?
		    1u : 0u;
		IOLockLock(reportLock);
		report.part_count = final;
		report.part_obs_samples = samples;
		report.part_obs_first = first;
		report.part_obs_first_ms = firstMs;
		report.part_obs_first_nz = firstNz;
		report.part_obs_first_nz_ms = firstNzMs;
		report.part_obs_final = final;
		report.part_obs_final_ms = finalMs;
		report.part_obs_changes = changes;
		report.part_obs_stable = stable;
		report.part_obs_stable_ms = stableMs;
		report.part_obs_timed_out = 0;
		report.part_obs_none = 0;
		report.part_obs_error = 0;
		report.part_obs_reported = report.part_reported;
		IOLockUnlock(reportLock);
		if (stable != 0) {
			break;
		}
		if (elapsed >= GTA4L_EMMC_BLOCK_PART_OBSERVE_MS) {
			timedOut = 1;
			none = (final == 0) ? 1u : 0u;
			break;
		}
		IOSleep(GTA4L_EMMC_BLOCK_PART_OBSERVE_STEP_MS);
		elapsed += GTA4L_EMMC_BLOCK_PART_OBSERVE_STEP_MS;
		if (elapsed > GTA4L_EMMC_BLOCK_PART_OBSERVE_MS) {
			elapsed = GTA4L_EMMC_BLOCK_PART_OBSERVE_MS;
		}
	}
	IOLockLock(reportLock);
	report.part_obs_samples = samples;
	report.part_obs_timed_out = timedOut;
	report.part_obs_none = none;
	report.part_obs_error = error;
	report.part_obs_reported = report.part_reported;
	IOLockUnlock(reportLock);
	panicWithReport();
}

void
Gta4lEmmcBlock::runReport()
{
	IOMedia *media;
	uint64_t base = 0;
	uint64_t size = 0;
	uint64_t actual = 0;
	int whole = 0;
	int writable = 0;
	int check;
	uint32_t waited = 0;
	uint32_t partWaited = 0;
	uint32_t partCount;
	OSBoolean *wholeProperty;
	OSBoolean *writableProperty;
	OSNumber *baseProperty;
	OSNumber *sizeProperty;
	OSString *contentProperty;
	IOMemoryDescriptor *descriptor;
	IOReturn status;
	uint8_t sector[GTA4L_EMMC_BLOCK_BYTES];
	struct qual_result twoQual;
	struct qual_result threeQual;

	bzero(&report, sizeof(report));
	bzero(sector, sizeof(sector));
	bzero(&twoQual, sizeof(twoQual));
	bzero(&threeQual, sizeof(threeQual));
	report.rc = 0;
	report.stop = 0;
	/* The opt-in token selects the PARTOBS report form even if the report
	 * stops before the observation window starts. The fields stay zero
	 * until the observation publishes its first coherent sample. */
	report.part_obs = partObsMode ? 1u : 0u;
	report.part_obs_deadline_ms = GTA4L_EMMC_BLOCK_PART_OBSERVE_MS;
	report.part_obs_complete = 0;
	report.partmap = partCmpMode ? 1u : 0u;
	report.partmap_deadline_ms = GTA4L_EMMC_BLOCK_PARTMAP_DEADLINE_MS;
	report.partmap_complete = 0;
	report.partread = partReadMode ? 1u : 0u;
	report.partread_cases = gta4l_emmc_block_partread_case_count();
	report.partread_complete = 0;
	report.partread_reason = GTA4L_EMMC_BLOCK_PARTREAD_REASON_MEDIA;
	report.deblock = deblockMode ? 1u : 0u;
	report.deblock_cases = gta4l_emmc_block_deblock_case_count();
	report.deblock_complete = 0;
	report.deblock_reason = GTA4L_EMMC_BLOCK_DEBLOCK_REASON_MEDIA;
	report.deblock_segments = GTA4L_EMMC_BLOCK_DEBLOCK_SEGMENTS;
	report.breakup = breakupMode ? 1u : 0u;
	report.breakup_cases = gta4l_emmc_block_breakup_case_count();
	report.breakup_complete = 0;
	report.breakup_reason = GTA4L_EMMC_BLOCK_BREAKUP_REASON_MEDIA;
	report.breakup_segments = GTA4L_EMMC_BLOCK_BREAKUP_SEGMENTS;
	report.breakup_limit = GTA4L_EMMC_BLOCK_BREAKUP_READ_BLOCKS;
	report.sweep = sweepMode ? 1u : 0u;
	report.sweep_cases = gta4l_emmc_block_sweep_case_count();
	report.sweep_complete = 0;
	report.sweep_reason = GTA4L_EMMC_BLOCK_SWEEP_REASON_MEDIA;
	report.sweep_segments = GTA4L_EMMC_BLOCK_SWEEP_SEGMENTS;
	report.sweep_limit = GTA4L_EMMC_BLOCK_SWEEP_READ_BLOCKS;
	report.consume = consumeMode ? 1u : 0u;
	report.consume_cases = GTA4L_EMMC_BLOCK_CONSUME_CASES;
	report.consume_complete = 0;
	report.consume_reason = GTA4L_EMMC_BLOCK_CONSUME_REASON_MEDIA;
	report.consume_segments = GTA4L_EMMC_BLOCK_CONSUME_SEGMENTS;
	report.consume_limit = GTA4L_EMMC_BLOCK_CONSUME_MAX_BLOCKS;
	report.consume_capacity = capacityBlocks;
	report.width = widthMode ? 1u : 0u;
	report.width_cases = GTA4L_EMMC_BLOCK_WIDTH_CASES;
	report.width_complete = 0;
	report.width_reason = widthFailStage;
	report.width_switch = widthSwitch.requested;
	report.width_verified = widthSwitch.verified;
	report.width_hb = widthSwitch.host_before;
	report.width_ha = widthSwitch.host_after;
	report.width_rb = widthSwitch.switched;
	report.width_cmd6 = widthSwitch.cmd6_attempts;
	report.width_revert = widthRevert.requested;
	report.width_rverified = widthRevert.verified;
	report.width_rhb = widthRevert.host_before;
	report.width_rha = widthRevert.host_after;
	report.width_rcmd6 = widthRevert.cmd6_attempts;
	report.width_limit = GTA4L_EMMC_BLOCK_MAX_BLOCKS;
	report.width_segments = 1u;
	report.width_capacity = capacityBlocks;
	report.width_fail_stage = widthFailStage;
	report.width_fail_status = widthFailStatus;
	report.width_fail_actual = widthFailActual;
	memcpy(report.width_fail_digest, widthFailDigest,
	    sizeof(report.width_fail_digest));
	report.widthhold = (widthholdMode || widthpubMode) ? 1u : 0u;
	report.widthpub = widthpubMode ? 1u : 0u;
	report.widthhold_cases = widthholdCaseCount();
	report.widthhold_complete = 0u;
	report.widthhold_reason = widthholdFailStage;
	report.widthhold_switch = widthholdSwitch.requested;
	report.widthhold_verified = widthholdSwitch.verified;
	report.widthhold_hb = widthholdSwitch.host_before;
	report.widthhold_ha = widthholdSwitch.host_after;
	report.widthhold_rb = widthholdSwitch.switched;
	report.widthhold_cmd6 = widthholdSwitch.cmd6_attempts;
	report.widthhold_revert = widthholdRevert.requested;
	report.widthhold_rverified = widthholdRevert.verified;
	report.widthhold_rhb = widthholdRevert.host_before;
	report.widthhold_rha = widthholdRevert.host_after;
	report.widthhold_rcmd6 = widthholdRevert.cmd6_attempts;
	report.widthhold_rstatus = widthholdRevertStatus;
	report.widthhold_refs = 1u;
	report.widthhold_refbytes = GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BYTES;
	report.widthhold_refblocks = GTA4L_EMMC_BLOCK_WIDTHHOLD_REF_BLOCKS;
	report.widthhold_refstatus = (int32_t)widthholdRefStatus;
	report.widthhold_refchunks = widthholdRefChunks;
	report.widthhold_refstops = widthholdRefStops;
	report.widthhold_refstopfail = widthholdRefStopFail;
	memcpy(report.widthhold_refdigest, widthholdReferenceDigest,
	    sizeof(report.widthhold_refdigest));
	report.widthhold_limit = GTA4L_EMMC_BLOCK_MAX_BLOCKS;
	report.widthhold_segments = 1u;
	report.widthhold_capacity = capacityBlocks;
	report.widthhold_fail_index = widthholdFailIndex;
	report.widthhold_fail_status = widthholdFailStatus;
	report.widthhold_fail_actual = widthholdFailActual;
	report.widthhold_fail_start = widthholdFailStart;
	report.widthhold_fail_length = widthholdFailLength;
	report.widthhold_fail_span = widthholdFailSpan;
	report.widthhold_fail_blocks = widthholdFailBlocks;
	report.widthhold_fail_max = widthholdFailMax;
	memcpy(report.widthhold_fail_digest, widthholdFailDigest,
	    sizeof(report.widthhold_fail_digest));
	report.speed = (speedMode || bulkMode || windowsMode) ? 1u : 0u;
	report.bulk = bulkMode ? 1u : 0u;
	report.smmu = 0u;
	report.smmu_stage = GTA4L_EMMC_BLOCK_SMMU_STAGE_NONE;
	report.smmu_scr0 = 0u;
	report.smmu_id0 = 0u;
	report.smmu_nsmrg = 0u;
	report.smmu_index = 0xffffffffu;
	report.smmu_smr = 0u;
	report.smmu_s2cr = 0u;
	report.smmu_cb = 0u;
	report.smmu_decision = GTA4L_EMMC_BLOCK_SMMU_DECISION_NONE;
	report.dma = 0u;
	report.dma_mode = 0u;
	report.dma_smmu = GTA4L_EMMC_BLOCK_SMMU_DECISION_NONE;
	report.dma_cmp_pass = 0u;
	report.dma_cmp_total = 0u;
	report.dma_canary = 0u;
	report.dma_poison = 0u;
	report.dma_chunks = 0u;
	report.dma_bytes = 0u;
	report.dma_ticks = 0u;
	report.dma_dat = 0u;
	report.dma_fails = 0u;
	report.dma_stage = GTA4L_EMMC_BLOCK_DMA_STAGE_NONE;
	report.dma_ast = 0u;
	report.dma_aaddr = 0u;
	report.dma_desc = 0xffffffffu;
	report.dma_budget = 0u;
	report.dma_skip = 0u;
	report.bulk_region = GTA4L_EMMC_BLOCK_BULK_REGION_BYTES;
	report.bulk_chunks = 0u;
	report.bulk_bytes = 0u;
	report.bulk_windows = GTA4L_EMMC_BLOCK_BULK_WINDOWS;
	report.bulk_wpass = 0u;
	report.bulk_wfail = 0u;
	report.bulk_woffset = 0u;
	report.bulk_seed = GTA4L_EMMC_BLOCK_BULK_SEED;
	report.bulk_fail_stage = GTA4L_EMMC_BLOCK_BULK_STAGE_NONE;
	report.bulk_fail_status = 0;
	report.bulk_cancel = 0u;
	report.bulk_budget = 0u;
	report.bulk_ticks = 0u;
	report.bulk_hz = gta4l_emmc_platform_counter_hz();
	bzero(report.bulk_digest, sizeof(report.bulk_digest));
	if (speedMode || bulkMode || windowsMode) {
		const struct gta4l_emmc_bus_result *winning =
		    (speedFallback.requested != 0u) ? &speedFallback :
		    &speedSwitch;
		uint32_t rcgMask = GTA4L_EMMC_RCG_SRC_SEL_MASK |
		    GTA4L_EMMC_RCG_SRC_DIV_MASK |
		    GTA4L_EMMC_RCG_MODE_MASK;

		report.speed_hs = (speedHs.hs_after == 1u) ? 1u : 0u;
		report.speed_hsrb = speedHs.hs_before;
		report.speed_hsa = speedHs.hs_after;
		report.speed_rcg = speedHs.rcg_after & rcgMask;
		report.speed_hispd = speedControl;
		report.speed_wtry = GTA4L_EMMC_BLOCK_SPEED_BITS_8;
		report.speed_wfall =
		    (speedFallback.requested != 0u) ? 1u : 0u;
		/* The start path only attempts the 4-bit fallback after the
		 * 8-bit failure reported a verified rollback, so the two
		 * fallback facts are equivalent by construction. */
		report.speed_wroll = report.speed_wfall;
		report.speed_wid = winning->requested;
		report.speed_verified = winning->verified;
		report.speed_hb = winning->host_before;
		report.speed_ha = winning->host_after;
		report.speed_cmd6 = winning->cmd6_attempts;
		report.speed_base = speedBaseValid ? 1u : 0u;
		report.speed_fail_stage = speedFailStage;
		report.speed_fail_status = speedFailStatus;
		report.speed_limit = GTA4L_EMMC_BLOCK_MAX_BLOCKS;
		report.speed_segments = 1u;
		report.speed_capacity = capacityBlocks;
	}
#if defined(XNU_NATIVE_RAM_BLOCK) && XNU_NATIVE_RAM_BLOCK
	{
		uint32_t statsSeconds = 0u;

		if (PE_parse_boot_argn("gta4l-emmc-stats", &statsSeconds,
		    sizeof(statsSeconds)) && (statsSeconds != 0u) &&
		    (__atomic_exchange_n(&g_stats_started, 1u,
		    __ATOMIC_RELAXED) == 0u)) {
			uint32_t interval = 30u;
			(void)PE_parse_boot_argn("gta4l-emmc-stats-interval",
			    &interval, sizeof(interval));
			if (interval == 0u) {
				interval = 30u;
			}
			if (interval > statsSeconds) {
				interval = statsSeconds;
			}
			g_stats_deadline_s = statsSeconds;
			g_stats_interval_s = interval;
			{
				uint32_t q1 = 0u;

				if (PE_parse_boot_argn("gta4l-emmc-stats-q1",
				    &q1, sizeof(q1)) && (q1 != 0u)) {
					g_stats_q1 = 1u;
				}
			}
			g_stats_count = 0u;
			g_stats_armed = 1u;
		}
	}
#endif
#if defined(XNU_NATIVE_RAM_BLOCK) && XNU_NATIVE_RAM_BLOCK
	{
		uint32_t scratchValue = 0u;

		if (PE_parse_boot_argn("gta4l-emmc-scratch", &scratchValue,
		    sizeof(scratchValue)) && (scratchValue == 1u)) {
			/* The scratch page is inside the 6 GiB store. Keep the
			 * boot usable instead of returning without windows. */
			IOLog("GTA4L-EMMC SCRATCH: retired; ignoring the boot "
			    "argument\n");
		}
	}
#endif
	if (bulkMode) {
		runBulk();
		return;
	}
	if (windowsMode) {
		runWindows();
		if (g_stats_armed != 0u) {
			gta4l_stats_run();
		}
		return;
	}
	if (speedMode) {
		runSpeed();
		return;
	}
	if (widthholdMode || widthpubMode) {
		runWidthhold();
		return;
	}
	if (widthMode) {
		runWidth();
		return;
	}
	if (consumeMode) {
		runConsume();
		return;
	}
	if (sweepMode) {
		runSweep();
		return;
	}
	if (breakupMode) {
		runBreakup();
		return;
	}
	if (deblockMode) {
		runDeblock();
		return;
	}
	if (partReadMode) {
		runPartitionRead();
		return;
	}
	if (partCmpMode) {
		runPartitionComparison();
		return;
	}
	report.qual_ref_lba = GTA4L_EMMC_BLOCK_QUAL_LBA;
	report.qual_ref_blocks = GTA4L_EMMC_BLOCK_QUAL_REF_BLOCKS;
	media = nullptr;
	while (waited < GTA4L_EMMC_BLOCK_MEDIA_WAIT_MS) {
		if (reportCancel) {
			reportDone = true;
			return;
		}
		media = findWholeMedia();
		if (media != nullptr) {
			break;
		}
		IOSleep(GTA4L_EMMC_BLOCK_MEDIA_STEP_MS);
		waited += GTA4L_EMMC_BLOCK_MEDIA_STEP_MS;
	}
	report.media_valid = (media != nullptr) ? 1u : 0u;
	if (media == nullptr) {
		report.stop = 12;
		report.fail_valid = 1;
		report.fail_stage = 1;
		report.fail_code = 12;
		panicWithReport();
		return;
	}

	wholeProperty = OSDynamicCast(OSBoolean,
	    media->getProperty(kIOMediaWholeKey));
	writableProperty = OSDynamicCast(OSBoolean,
	    media->getProperty(kIOMediaWritableKey));
	baseProperty = OSDynamicCast(OSNumber,
	    media->getProperty(kIOMediaBaseKey));
	sizeProperty = OSDynamicCast(OSNumber,
	    media->getProperty(kIOMediaSizeKey));
	contentProperty = OSDynamicCast(OSString,
	    media->getProperty(kIOMediaContentKey));
	whole = ((wholeProperty != nullptr) && wholeProperty->getValue()) ? 1 : 0;
	writable = ((writableProperty != nullptr) &&
	    writableProperty->getValue()) ? 1 : 0;
	base = (baseProperty != nullptr) ? baseProperty->unsigned64BitValue() : 0;
	size = (sizeProperty != nullptr) ? sizeProperty->unsigned64BitValue() : 0;
	copyContent(mediaContent,
	    (contentProperty != nullptr) ? contentProperty->getCStringNoCopy() : nullptr);
	report.whole = (uint32_t)whole;
	report.base = base;
	report.size = size;
	report.writable = (uint32_t)writable;
	report.content = mediaContent;
	check = gta4l_emmc_block_media_check(base, size, capacityBlocks, whole,
	    writable);
	if (check != 0) {
		report.stop = 13;
		report.fail_valid = 1;
		report.fail_stage = 2;
		report.fail_code = check;
		media->release();
		panicWithReport();
		return;
	}

	if (chunkedMode) {
		report.qual_ref_valid =
		    readQualificationReference() ? 1u : 0u;
	}

	if (!media->open(this, 0, kIOStorageAccessReader)) {
		report.stop = 14;
		report.fail_valid = 1;
		report.fail_stage = 6;
		report.fail_code = kIOReturnNotOpen;
		media->release();
		panicWithReport();
		return;
	}

	if (chunkedMode) {
		qualifyMediaRead(media, GTA4L_EMMC_BLOCK_QUAL_TWO_BLOCKS,
		    &twoQual);
		report.qual_two_attempted = twoQual.attempted;
		report.qual_two_ok = twoQual.ok;
		report.qual_two_reason = twoQual.reason;
		report.qual_two_bytes = twoQual.bytes;
		report.qual_two_mismatch_valid = twoQual.mismatch_valid;
		report.qual_two_mismatch_offset = twoQual.mismatch_offset;
		report.qual_two_matches = twoQual.matches;
		report.qual_two_cmd18 = twoQual.cmd18;
		report.qual_two_cmd17 = twoQual.cmd17;
		report.qual_two_stops = twoQual.stops;
		report.qual_two_stop_failures = twoQual.stop_failures;
		if (reportCancel) {
			media->close(this, 0);
			media->release();
			reportDone = true;
			return;
		}
		qualifyMediaRead(media, GTA4L_EMMC_BLOCK_QUAL_THREE_BLOCKS,
		    &threeQual);
		report.qual_three_attempted = threeQual.attempted;
		report.qual_three_ok = threeQual.ok;
		report.qual_three_reason = threeQual.reason;
		report.qual_three_bytes = threeQual.bytes;
		report.qual_three_mismatch_valid =
		    threeQual.mismatch_valid;
		report.qual_three_mismatch_offset =
		    threeQual.mismatch_offset;
		report.qual_three_matches = threeQual.matches;
		report.qual_three_cmd18 = threeQual.cmd18;
		report.qual_three_cmd17 = threeQual.cmd17;
		report.qual_three_stops = threeQual.stops;
		report.qual_three_stop_failures =
		    threeQual.stop_failures;
		if (reportCancel) {
			media->close(this, 0);
			media->release();
			reportDone = true;
			return;
		}
	}

	descriptor = IOMemoryDescriptor::withAddress(sector,
	    GTA4L_EMMC_BLOCK_BYTES, kIODirectionIn);
	if (descriptor == nullptr) {
		report.stop = 14;
		report.fail_valid = 1;
		report.fail_stage = 3;
		report.fail_code = -1;
		media->close(this, 0);
		media->release();
		panicWithReport();
		return;
	}
	report.read_attempted = 1;
	status = media->read(this,
	    (UInt64)GTA4L_EMMC_BLOCK_REPORT_LBA * GTA4L_EMMC_BLOCK_BYTES,
	    descriptor, nullptr, &actual);
	descriptor->release();
	report.read_bytes = actual;
	if ((status != kIOReturnSuccess) ||
	    (actual != GTA4L_EMMC_BLOCK_BYTES)) {
		report.stop = 14;
		report.fail_valid = 1;
		report.fail_stage = 4;
		report.fail_code = (status != kIOReturnSuccess) ? status :
		    (int32_t)actual;
		media->close(this, 0);
		media->release();
		panicWithReport();
		return;
	}
	report.read_ok = 1;
	report.read_sum = gta4l_emmc_block_sum(sector,
	    GTA4L_EMMC_BLOCK_BYTES);
	report.same = (baselineValid && (report.read_sum == baselineSum)) ?
	    1u : 0u;
	if (report.same == 0) {
		report.stop = 14;
		report.fail_valid = 1;
		report.fail_stage = 5;
		report.fail_code = (int32_t)report.read_sum;
		media->close(this, 0);
		media->release();
		panicWithReport();
		return;
	}
	report.part_expected = gta4l_emmc_block_gpt_entries(sector,
	    GTA4L_EMMC_BLOCK_BYTES);
	media->close(this, 0);
	media->release();

	if (partObsMode) {
		runPartitionObservation();
		return;
	}

	report.part_error = 0;
	while (partWaited < GTA4L_EMMC_BLOCK_PART_WAIT_MS) {
		if (reportCancel) {
			reportDone = true;
			return;
		}
		partCount = countPartitions();
		if (report.part_error != 0) {
			report.stop = 15;
			break;
		}
		if (partCount != 0) {
			report.part_count = partCount;
			break;
		}
		IOSleep(GTA4L_EMMC_BLOCK_MEDIA_STEP_MS);
		partWaited += GTA4L_EMMC_BLOCK_MEDIA_STEP_MS;
	}
	report.part_wait_ms = partWaited;
	if (report.part_error == 0) {
		report.part_count = countPartitions();
		if (report.part_error != 0) {
			report.stop = 15;
		}
	}
	panicWithReport();
}

void
Gta4lEmmcBlock::fillWatchdogReport(void)
{
	/* The watchdog must not stall on the controller gate: a bounded
	 * try-lock snapshot is reported as coherent (1) or not (0). */
	(void)snapshotReport(watchdogReport, false);
	watchdogReport->rc = 16;
	watchdogReport->stop = 16;
	watchdogReport->fail_valid = 1;
	watchdogReport->fail_stage = 16;
	watchdogReport->fail_code = 16;
}

void
Gta4lEmmcBlock::watchdogEntry(void *context, wait_result_t waitResult)
{
	Gta4lEmmcBlock *self = static_cast<Gta4lEmmcBlock *>(context);
	uint32_t waited = 0;

	(void)waitResult;
	if (self == nullptr) {
		thread_terminate(current_thread());
		return;
	}
	if (self->watchdogReport == nullptr) {
		panic("GTA4L-EMMC P5 REPORT: watchdog snapshot unavailable");
		self->release();
		thread_terminate(current_thread());
		return;
	}
	while (waited < GTA4L_EMMC_BLOCK_WATCHDOG_MS) {
		if (self->reportDone) {
			self->release();
			thread_terminate(current_thread());
			return;
		}
		IOSleep(GTA4L_EMMC_BLOCK_MEDIA_STEP_MS);
		waited += GTA4L_EMMC_BLOCK_MEDIA_STEP_MS;
	}
	if (!self->reportDone && self->claimTerminal()) {
		uint32_t length;

		bzero(self->watchdogReport, sizeof(*self->watchdogReport));
		self->fillWatchdogReport();
		self->reportDone = true;
		length = gta4l_emmc_block_report_format(self->watchdogBuffer,
		    GTA4L_EMMC_BLOCK_REPORT_BYTES, self->watchdogReport);
		if (length == 0) {
			panic("GTA4L-EMMC P5 REPORT: watchdog format failed");
		} else {
			panic("%s", self->watchdogBuffer);
		}
	}
	self->release();
	thread_terminate(current_thread());
}

void
Gta4lEmmcBlock::reportEntry(void *context, wait_result_t waitResult)
{
	Gta4lEmmcBlock *self = static_cast<Gta4lEmmcBlock *>(context);

	(void)waitResult;
	if (self != nullptr) {
		self->runReport();
		self->release();
	}
	thread_terminate(current_thread());
}

#if GTA4L_EMMC_BLOCK_VERIFY_BUILT
static struct gta4l_verified_window_state *
gta4l_verified_by_uuid(const char *uuid)
{
	uint32_t index;

	if (uuid == nullptr) {
		return nullptr;
	}
	for (index = 0; index < 2u; index++) {
		if ((gta4l_verified_window[index].ready != 0u) &&
		    (gta4l_verified_window[index].uuid_text != nullptr) &&
		    (strcmp(gta4l_verified_window[index].uuid_text,
		    uuid) == 0)) {
			return &gta4l_verified_window[index];
		}
	}
	return nullptr;
}

static IOService *
gta4l_verified_media_by_uuid(const char *uuid, uint32_t *matches)
{
	OSDictionary *matching;
	OSDictionary *properties;
	OSString *wanted;
	OSIterator *iterator;
	IOService *media = nullptr;

	*matches = 0u;
	matching = IOService::serviceMatching("IOMedia");
	properties = OSDictionary::withCapacity(1);
	wanted = OSString::withCString(uuid);
	if ((matching == nullptr) || (properties == nullptr) ||
	    (wanted == nullptr)) {
		OSSafeReleaseNULL(wanted);
		OSSafeReleaseNULL(properties);
		OSSafeReleaseNULL(matching);
		return nullptr;
	}
	if (!properties->setObject("UUID", wanted) ||
	    !matching->setObject("IOPropertyMatch", properties)) {
		wanted->release();
		properties->release();
		matching->release();
		return nullptr;
	}
	wanted->release();
	properties->release();
	iterator = IOService::getMatchingServices(matching);
	matching->release();
	if (iterator == nullptr) {
		return nullptr;
	}
	while (OSObject *object = iterator->getNextObject()) {
		IOService *found = OSDynamicCast(IOService, object);

		if (found == nullptr) {
			continue;
		}
		(*matches)++;
		if (*matches == 1u) {
			media = found;
		}
	}
	iterator->release();
	return (*matches == 1u) ? media : nullptr;
}

static IOService *
gta4l_verified_media_by_dev(dev_t device, uint32_t *matches)
{
	OSDictionary *matching;
	OSDictionary *properties;
	OSNumber *majorNumber;
	OSNumber *minorNumber;
	OSIterator *iterator;
	IOService *media = nullptr;

	*matches = 0u;
	matching = IOService::serviceMatching("IOMedia");
	properties = OSDictionary::withCapacity(2);
	majorNumber = OSNumber::withNumber(
	    static_cast<unsigned>(major(static_cast<uint32_t>(device))), 32);
	minorNumber = OSNumber::withNumber(
	    static_cast<unsigned>(minor(static_cast<uint32_t>(device))), 32);
	if ((matching == nullptr) || (properties == nullptr) ||
	    (majorNumber == nullptr) || (minorNumber == nullptr)) {
		OSSafeReleaseNULL(minorNumber);
		OSSafeReleaseNULL(majorNumber);
		OSSafeReleaseNULL(properties);
		OSSafeReleaseNULL(matching);
		return nullptr;
	}
	if (!properties->setObject(gIOBSDMajorKey, majorNumber) ||
	    !properties->setObject(gIOBSDMinorKey, minorNumber) ||
	    !matching->setObject("IOPropertyMatch", properties)) {
		minorNumber->release();
		majorNumber->release();
		properties->release();
		matching->release();
		return nullptr;
	}
	minorNumber->release();
	majorNumber->release();
	properties->release();
	iterator = IOService::getMatchingServices(matching);
	matching->release();
	if (iterator == nullptr) {
		return nullptr;
	}
	while (OSObject *object = iterator->getNextObject()) {
		IOService *found = OSDynamicCast(IOService, object);

		if (found == nullptr) {
			continue;
		}
		(*matches)++;
		if (*matches == 1u) {
			media = found;
		}
	}
	iterator->release();
	return (*matches == 1u) ? media : nullptr;
}

static bool
gta4l_verified_media_for_state(IOService *media,
    const struct gta4l_verified_window_state *state)
{
	IOService *provider;

	if ((media == nullptr) || (state == nullptr) ||
	    (state->ready == 0u)) {
		return false;
	}
	for (provider = media->getProvider();
	    provider != nullptr; provider = provider->getProvider()) {
		Gta4lEmmcBlock *window =
		    OSDynamicCast(Gta4lEmmcBlock, provider);

		if (window == nullptr) {
			continue;
		}
		return (window->windowName() != nullptr) &&
		    (strcmp(window->windowName(), state->label) == 0);
	}
	return false;
}

extern "C" int
native_verified_block_root_authorized(dev_t device)
{
	uint32_t matches;
	IOService *media;
	OSString *identity;
	struct gta4l_verified_window_state *state;

	media = gta4l_verified_media_by_dev(device, &matches);
	if ((media == nullptr) || (matches != 1u)) {
		return 0;
	}
	identity = OSDynamicCast(OSString, media->getProperty("UUID"));
	state = (identity == nullptr) ? nullptr :
	    gta4l_verified_by_uuid(identity->getCStringNoCopy());
	if (!gta4l_verified_media_for_state(media, state)) {
		return 0;
	}
	gta4l_root_mount_seen = true;
	return 1;
}

extern "C" int
native_verified_block_volume_device(const char *uuid, dev_t *device,
    char *path, size_t size)
{
	uint32_t matches;
	IOService *media;
	OSString *name;
	OSNumber *majorNumber;
	OSNumber *minorNumber;
	struct gta4l_verified_window_state *state;
	dev_t candidate;

	if ((uuid == nullptr) || (device == nullptr) || (path == nullptr) ||
	    (size < 6u) || (strlen(uuid) != 36u)) {
		return 0;
	}
	state = gta4l_verified_by_uuid(uuid);
	if (state == nullptr) {
		return 0;
	}
	media = gta4l_verified_media_by_uuid(uuid, &matches);
	if ((media == nullptr) || (matches != 1u) ||
	    !gta4l_verified_media_for_state(media, state)) {
		return 0;
	}
	name = OSDynamicCast(OSString, media->getProperty(gIOBSDNameKey));
	majorNumber = OSDynamicCast(OSNumber,
	    media->getProperty(gIOBSDMajorKey));
	minorNumber = OSDynamicCast(OSNumber,
	    media->getProperty(gIOBSDMinorKey));
	if ((name == nullptr) || (majorNumber == nullptr) ||
	    (minorNumber == nullptr) || !name->getLength() ||
	    (name->getLength() >= size - 6u) ||
	    (majorNumber->unsigned64BitValue() > 255u) ||
	    (minorNumber->unsigned64BitValue() > 0xffffffu)) {
		return 0;
	}
	candidate = static_cast<dev_t>(makedev(
	    majorNumber->unsigned32BitValue(),
	    minorNumber->unsigned32BitValue()));
	if (!native_verified_block_root_authorized(candidate)) {
		return 0;
	}
	snprintf(path, size, "/dev/%s", name->getCStringNoCopy());
	*device = candidate;
	return 1;
}

extern "C" int
native_verified_block_manifest_sha384(dev_t device, const char *uuid,
    uint8_t digest[48])
{
	IOService *media;
	OSString *identity;
	struct gta4l_verified_window_state *state;
	uint32_t matches;

	if (digest == nullptr) {
		return 0;
	}
	bzero(digest, 48u);
	if ((uuid == nullptr) || (strlen(uuid) != 36u)) {
		return 0;
	}
	if (!native_verified_block_root_authorized(device)) {
		return 0;
	}
	media = gta4l_verified_media_by_dev(device, &matches);
	if ((media == nullptr) || (matches != 1u)) {
		return 0;
	}
	identity = OSDynamicCast(OSString, media->getProperty("UUID"));
	if ((identity == nullptr) ||
	    (strcmp(identity->getCStringNoCopy(), uuid) != 0)) {
		return 0;
	}
	state = gta4l_verified_by_uuid(uuid);
	if ((state == nullptr) || (state->envelope == nullptr)) {
		return 0;
	}
	memcpy(digest, state->manifest_sha384, 48u);
	return 1;
}
static bool
gta4l_vread_read(IOService *client, IOMedia *media, uint64_t offset,
    uint32_t bytes, uint8_t *buffer, IOReturn *statusOut,
    UInt64 *actualOut)
{
	IOMemoryDescriptor *descriptor;
	IOReturn status;
	UInt64 actual = 0;

	if (statusOut != nullptr) {
		*statusOut = kIOReturnBadArgument;
	}
	if (actualOut != nullptr) {
		*actualOut = 0;
	}
	if ((media == nullptr) || (buffer == nullptr) || (bytes == 0u)) {
		return false;
	}
	descriptor = IOMemoryDescriptor::withAddress(buffer, bytes,
	    kIODirectionIn);
	if (descriptor == nullptr) {
		if (statusOut != nullptr) {
			*statusOut = kIOReturnNoMemory;
		}
		return false;
	}
	status = media->read(client, offset, descriptor, nullptr, &actual);
	descriptor->release();
	if (statusOut != nullptr) {
		*statusOut = status;
	}
	if (actualOut != nullptr) {
		*actualOut = actual;
	}
	return (status == kIOReturnSuccess) && (actual == bytes);
}

static uint32_t
gta4l_vread_spans(uint64_t image_bytes, uint64_t start, uint32_t bytes)
{
	struct gta4l_emmc_block_verify_span spans[
	    GTA4L_EMMC_BLOCK_VERIFY_MAX_SPANS];

	return gta4l_emmc_block_verify_spans(image_bytes, start,
	    start + bytes, spans, GTA4L_EMMC_BLOCK_VERIFY_MAX_SPANS);
}

static uint32_t
gta4l_vread_status_code(IOReturn status, UInt64 actual, uint32_t bytes)
{
	if ((status == kIOReturnSuccess) && (actual == (UInt64)bytes)) {
		return 0u;
	}
	if (status == kIOReturnSuccess) {
		return 4u;
	}
	if (status == kIOReturnBadArgument) {
		return 1u;
	}
	if (status == kIOReturnNotOpen) {
		return 2u;
	}
	if (status == kIOReturnIOError) {
		return 3u;
	}
	if (status == kIOReturnNotPermitted) {
		return 5u;
	}
	if (status == kIOReturnNoMedia) {
		return 6u;
	}
	return 0xfu;
}

static void
gta4l_vread_failure(uint32_t *failCase, int32_t *failStatus,
    uint64_t *failBlock, uint64_t *failActual, uint32_t *reason,
    uint32_t *statuses, uint32_t caseIndex, IOReturn status, uint64_t block,
    uint64_t actual, uint32_t caseReason)
{
	static const uint32_t caseBytes[GTA4L_EMMC_BLOCK_VREAD_CASES] = {
		4096u, 4096u, 512u, 1024u, 1536u, 32768u, 0u, 0u
	};
	uint32_t code;

	if (*failCase == 0xffffffffu) {
		*failCase = caseIndex;
		*failStatus = (int32_t)status;
		*failBlock = block;
		*failActual = actual;
		*reason = caseReason;
	}
	if ((caseIndex == GTA4L_EMMC_BLOCK_VREAD_CASE_WRITE) ||
	    (caseIndex == GTA4L_EMMC_BLOCK_VREAD_CASE_EXPORT)) {
		code = (status == kIOReturnSuccess) ? 0xfu :
		    gta4l_vread_status_code(status, 0u, 1u);
	} else {
		code = gta4l_vread_status_code(status, actual,
		    caseBytes[caseIndex]);
	}
	*statuses |= (code & 0xfu) << (caseIndex * 4u);
}

#define GTA4L_VREAD_TARGET_OK 0u
#define GTA4L_VREAD_TARGET_NO_VOLUME 1u
#define GTA4L_VREAD_TARGET_DEPTH 2u
#define GTA4L_VREAD_TARGET_NO_POSITION 3u
#define GTA4L_VREAD_TARGET_SIZE 4u
#define GTA4L_VREAD_TARGET_OPEN 5u

static uint32_t
gta4l_vread_target_diag(uint32_t depth, uint32_t wholes, uint32_t code,
    uint32_t writable, uint32_t opened, uint32_t volumeFound)
{
	return (depth & 0xffu) | ((wholes & 0xffu) << 8) |
	    ((code & 0xffu) << 16) |
	    ((writable & 1u) << 24) | ((opened & 1u) << 25) |
	    ((volumeFound & 1u) << 26);
}

static IOMedia *
gta4l_vread_whole_media(IOMedia *volume, IOService *window,
    IOService *client, uint64_t expectedBytes, uint64_t *bytes,
    uint32_t *diag)
{
	IOService *provider;
	IOMedia *found = nullptr;
	uint32_t depth = 0u;
	uint32_t wholes = 0u;
	uint32_t code = GTA4L_VREAD_TARGET_NO_VOLUME;
	uint32_t writable = 0u;
	uint32_t opened = 0u;
	uint32_t volumeFound = (volume != nullptr) ? 1u : 0u;

	if (bytes != nullptr) {
		*bytes = 0u;
	}
	if ((volume == nullptr) || (window == nullptr) ||
	    (client == nullptr) || (expectedBytes == 0u)) {
		if (diag != nullptr) {
			*diag = gta4l_vread_target_diag(0u, 0u, code, 0u, 0u,
			    volumeFound);
		}
		return nullptr;
	}
	code = GTA4L_VREAD_TARGET_NO_POSITION;
	for (provider = volume->getProvider();
	    (provider != nullptr) && (provider != window);
	    provider = provider->getProvider()) {
		OSBoolean *whole;
		OSBoolean *writableProperty;
		OSNumber *size;
		IOService *parent;

		if (++depth > GTA4L_EMMC_BLOCK_WINDOWS_ANCESTRY_DEPTH) {
			code = GTA4L_VREAD_TARGET_DEPTH;
			goto done;
		}
		whole = OSDynamicCast(OSBoolean,
		    provider->getProperty(kIOMediaWholeKey));
		if ((whole == nullptr) || !whole->getValue()) {
			continue;
		}
		wholes++;
		parent = provider->getProvider();
		if ((parent == nullptr) || (parent->getProvider() != window)) {
			continue;
		}
		size = OSDynamicCast(OSNumber,
		    provider->getProperty(kIOMediaSizeKey));
		if ((size == nullptr) ||
		    (size->unsigned64BitValue() != expectedBytes)) {
			code = GTA4L_VREAD_TARGET_SIZE;
			goto done;
		}
		writableProperty = OSDynamicCast(OSBoolean,
		    provider->getProperty(kIOMediaWritableKey));
		writable = ((writableProperty != nullptr) &&
		    writableProperty->getValue()) ? 1u : 0u;
		found = static_cast<IOMedia *>(provider);
		break;
	}
	if (found == nullptr) {
		goto done;
	}
	if (!found->open(client, 0, kIOStorageAccessReader)) {
		found = nullptr;
		code = GTA4L_VREAD_TARGET_OPEN;
		goto done;
	}
	opened = 1u;
	code = GTA4L_VREAD_TARGET_OK;
	if (bytes != nullptr) {
		*bytes = expectedBytes;
	}
done:
	if (diag != nullptr) {
		*diag = gta4l_vread_target_diag(depth, wholes, code, writable,
		    opened, volumeFound);
	}
	return found;
}

bool
Gta4lEmmcBlock::runVread(Gta4lEmmcBlock **pending,
    const struct gta4l_emmc_block_manifest *manifest)
{
	static const char *uuids[2] = {
		GTA4L_EMMC_BLOCK_WINDOWS_OS_UUID,
		GTA4L_EMMC_BLOCK_WINDOWS_SYSTEMOS_UUID
	};
	static const char *stateLabels[2] = { "OS", "SystemOS" };
	IOMedia *media[2] = {};
	IOMedia *whole[2] = {};
	Gta4lEmmcBlock *windowByIndex[2] = {};
	Gta4lEmmcBlock *osWindow = nullptr;
	uint8_t *buffer = nullptr;
	struct gta4l_emmc_block_sha256_ctx caseSha;
	struct gta4l_emmc_block_sha256_ctx seqSha;
	uint8_t caseDigest[32];
	uint8_t seqDigest[32];
	uint32_t mask = 0u;
	uint32_t passed = 0u;
	uint32_t windows = 0u;
	uint32_t spans = 0u;
	uint32_t writeRefused = 0u;
	uint32_t exports = 0u;
	uint32_t seqMs = 0u;
	uint32_t statuses = 0u;
	uint32_t targetDiag[2] = {};
	uint32_t targetsOk = 0u;
	uint32_t mwhole = 0u;
	uint64_t msize = 0u;
	uint32_t failCase = 0xffffffffu;
	uint32_t reason = GTA4L_EMMC_BLOCK_VREAD_REASON_NONE;
	int32_t failStatus = 0;
	uint64_t failBlock = 0;
	uint64_t failActual = 0;
	uint64_t seqBytes = 0;
	uint64_t seqStart = 0;
	uint64_t seqTicks = 0;
	uint64_t hz;
	uint64_t osSize = 0;
	uint64_t systemosSize = 0;
	uint32_t index;
	const char *osUuid = GTA4L_EMMC_BLOCK_WINDOWS_OS_UUID;
	dev_t device = 0;
	char path[64];
	uint8_t digest[48];
	struct gta4l_verified_window_state *osState;

	if ((pending == nullptr) || (manifest == nullptr)) {
		return false;
	}
	osState = gta4l_verified_by_label("OS");
	gta4l_emmc_block_sha256_init(&caseSha);
	gta4l_emmc_block_sha256_init(&seqSha);
	for (index = 0; index < manifest->count; index++) {
		if ((strcmp(manifest->window[index].name, "OS") == 0)) {
			osWindow = pending[index];
			osSize = manifest->window[index].size;
			windowByIndex[0] = pending[index];
		} else if (strcmp(manifest->window[index].name,
		    "SystemOS") == 0) {
			systemosSize = manifest->window[index].size;
			windowByIndex[1] = pending[index];
		}
	}
	if (osWindow == nullptr) {
		reason = GTA4L_EMMC_BLOCK_VREAD_REASON_MEDIA;
	}
	for (index = 0; index < 2u; index++) {
		uint32_t matches = 0;
		IOService *service = gta4l_verified_media_by_uuid(uuids[index],
		    &matches);

		media[index] = static_cast<IOMedia *>(service);
		if ((media[index] != nullptr) &&
		    !gta4l_verified_media_for_state(media[index],
		    gta4l_verified_by_label(stateLabels[index]))) {
			media[index] = nullptr;
			if (reason == GTA4L_EMMC_BLOCK_VREAD_REASON_NONE) {
				reason = GTA4L_EMMC_BLOCK_VREAD_REASON_MEDIA;
			}
		}
		if (media[index] != nullptr) {
			uint64_t mediaBytes = 0u;

			windows++;
			if (windowByIndex[index] == nullptr) {
				whole[index] = nullptr;
				targetDiag[index] = gta4l_vread_target_diag(
				    0u, 0u, GTA4L_VREAD_TARGET_NO_VOLUME, 0u,
				    0u, 1u);
			} else {
				whole[index] = gta4l_vread_whole_media(
				    media[index], windowByIndex[index], this,
				    (uint64_t)windowByIndex[index]
				    ->capacityBlocks * GTA4L_EMMC_BLOCK_BYTES,
				    &mediaBytes, &targetDiag[index]);
			}
			if ((whole[index] != nullptr) &&
			    (index == 0u) && (mediaBytes != 0u)) {
				msize = mediaBytes;
			}
			if (whole[index] == nullptr) {
				windows--;
				if (reason ==
				    GTA4L_EMMC_BLOCK_VREAD_REASON_NONE) {
					reason =
					    GTA4L_EMMC_BLOCK_VREAD_REASON_MEDIA;
				}
			}
		}
	}
	targetsOk = ((whole[0] != nullptr) && (whole[1] != nullptr) &&
	    (osWindow != nullptr)) ? 1u : 0u;
	if (targetsOk == 0u) {
		reason = GTA4L_EMMC_BLOCK_VREAD_REASON_MEDIA;
	} else {
		mwhole = 1u;
	}
	buffer = (uint8_t *)IOMallocAligned(32768u, PAGE_SIZE);
	if (buffer == nullptr) {
		reason = GTA4L_EMMC_BLOCK_VREAD_REASON_MEMORY;
		goto done;
	}
	if (targetsOk == 0u) {
		for (index = 0; index < 6u; index++) {
			statuses |= 7u << (index * 4u);
		}
	}
	if (targetsOk != 0u) {
		/* OS APFS container superblock. */
		{
			IOReturn status = kIOReturnError;
			UInt64 actual = 0;

			if (!gta4l_vread_read(this, whole[0], 0u, 4096u, buffer,
			    &status, &actual)) {
				gta4l_vread_failure(&failCase, &failStatus, &failBlock,
				    &failActual, &reason, &statuses,
				    GTA4L_EMMC_BLOCK_VREAD_CASE_OS, status, 0u,
				    actual, GTA4L_EMMC_BLOCK_VREAD_REASON_READ);
			} else {
				gta4l_emmc_block_sha256_update(&caseSha, buffer, 4096u);
				mask |= 1u << GTA4L_EMMC_BLOCK_VREAD_CASE_OS;
				passed++;
				spans += gta4l_vread_spans(osSize, 0u, 4096u);
			}
		}
		/* SystemOS APFS superblock. */
		{
			IOReturn status = kIOReturnError;
			UInt64 actual = 0;

			if (!gta4l_vread_read(this, whole[1], 0u, 4096u, buffer,
			    &status, &actual)) {
				gta4l_vread_failure(&failCase, &failStatus, &failBlock,
				    &failActual, &reason, &statuses,
				    GTA4L_EMMC_BLOCK_VREAD_CASE_SYSTEMOS, status, 0u,
				    actual, GTA4L_EMMC_BLOCK_VREAD_REASON_READ);
			} else {
				gta4l_emmc_block_sha256_update(&caseSha, buffer, 4096u);
				mask |= 1u << GTA4L_EMMC_BLOCK_VREAD_CASE_SYSTEMOS;
				passed++;
				spans += gta4l_vread_spans(systemosSize, 0u, 4096u);
			}
		}
		/* Unaligned 512-byte read inside a span. */
		{
			IOReturn status = kIOReturnError;
			UInt64 actual = 0;

			if (!gta4l_vread_read(this, whole[0], 512u, 512u, buffer,
			    &status, &actual)) {
				gta4l_vread_failure(&failCase, &failStatus, &failBlock,
				    &failActual, &reason, &statuses,
				    GTA4L_EMMC_BLOCK_VREAD_CASE_UNALIGNED, status,
				    1u, actual,
				    GTA4L_EMMC_BLOCK_VREAD_REASON_READ);
			} else {
				gta4l_emmc_block_sha256_update(&caseSha, buffer, 512u);
				mask |= 1u << GTA4L_EMMC_BLOCK_VREAD_CASE_UNALIGNED;
				passed++;
				spans += gta4l_vread_spans(osSize, 512u, 512u);
			}
		}
		/* Read crossing a span boundary. */
		{
			IOReturn status = kIOReturnError;
			UInt64 actual = 0;

			if (!gta4l_vread_read(this, whole[0], 7u * 512u, 1024u,
			    buffer, &status, &actual)) {
				gta4l_vread_failure(&failCase, &failStatus, &failBlock,
				    &failActual, &reason, &statuses,
				    GTA4L_EMMC_BLOCK_VREAD_CASE_CROSS, status, 7u,
				    actual, GTA4L_EMMC_BLOCK_VREAD_REASON_READ);
			} else {
				gta4l_emmc_block_sha256_update(&caseSha, buffer, 1024u);
				mask |= 1u << GTA4L_EMMC_BLOCK_VREAD_CASE_CROSS;
				passed++;
				spans += gta4l_vread_spans(osSize, 7u * 512u, 1024u);
			}
		}
		/* OS final partial span: 1,536 bytes in the production image. */
		if (osSize >= 1536u) {
			IOReturn status = kIOReturnError;
			UInt64 actual = 0;

			if (!gta4l_vread_read(this, whole[0], osSize - 1536u, 1536u,
			    buffer, &status, &actual)) {
				gta4l_vread_failure(&failCase, &failStatus, &failBlock,
				    &failActual, &reason, &statuses,
				    GTA4L_EMMC_BLOCK_VREAD_CASE_LAST, status,
				    (osSize - 1536u) / GTA4L_EMMC_BLOCK_BYTES,
				    actual, GTA4L_EMMC_BLOCK_VREAD_REASON_READ);
			} else {
				gta4l_emmc_block_sha256_update(&caseSha, buffer, 1536u);
				mask |= 1u << GTA4L_EMMC_BLOCK_VREAD_CASE_LAST;
				passed++;
				spans += gta4l_vread_spans(osSize, osSize - 1536u,
				    1536u);
			}
		}
		/* Bounded 4 MiB sequential read; the storage stack splits it into
		 * the advertised 32 KiB requests, each through the verified path. */
		hz = gta4l_emmc_platform_counter_hz();
		seqStart = gta4l_emmc_platform_counter();
		{
			uint64_t position = 0;
			bool ok = true;

			while (position < GTA4L_EMMC_BLOCK_VREAD_SEQ_BYTES) {
				IOReturn status = kIOReturnError;
				UInt64 actual = 0;

				if (!gta4l_vread_read(this, whole[0], position, 32768u,
				    buffer, &status, &actual)) {
					gta4l_vread_failure(&failCase, &failStatus,
					    &failBlock, &failActual, &reason, &statuses,
					    GTA4L_EMMC_BLOCK_VREAD_CASE_SEQ, status,
					    position / GTA4L_EMMC_BLOCK_BYTES, actual,
					    GTA4L_EMMC_BLOCK_VREAD_REASON_READ);
					ok = false;
					break;
				}
				gta4l_emmc_block_sha256_update(&seqSha, buffer, 32768u);
				spans += gta4l_vread_spans(osSize, position, 32768u);
				seqBytes += 32768u;
				position += 32768u;
			}
			if (ok && (seqBytes == GTA4L_EMMC_BLOCK_VREAD_SEQ_BYTES)) {
				mask |= 1u << GTA4L_EMMC_BLOCK_VREAD_CASE_SEQ;
				passed++;
			}
		}
		seqTicks = gta4l_emmc_platform_counter() - seqStart;
		if (hz != 0u) {
			seqMs = (uint32_t)((seqTicks * 1000u) / hz);
		}
	}
	/* One write must be refused before any I/O. */
	{
		IOMemoryDescriptor *descriptor;
		IOStorageCompletion completion;
		struct gta4l_verify_completion record = {};
		IOReturn status;

		descriptor = IOMemoryDescriptor::withAddress(buffer, 512u,
		    kIODirectionOut);
		if (descriptor == nullptr) {
			gta4l_vread_failure(&failCase, &failStatus, &failBlock,
			    &failActual, &reason, &statuses,
			    GTA4L_EMMC_BLOCK_VREAD_CASE_WRITE,
			    kIOReturnNoMemory, 0u, 0u,
			    GTA4L_EMMC_BLOCK_VREAD_REASON_WRITE);
		} else {
			completion.target = &record;
			completion.action = gta4l_verify_completion_action;
			completion.parameter = nullptr;
			status = osWindow->doAsyncReadWrite(descriptor, 0u, 1u,
			    nullptr, &completion);
			descriptor->release();
			if ((status == kIOReturnNotWritable) &&
			    (record.called == false)) {
				writeRefused = 1u;
				mask |= 1u << GTA4L_EMMC_BLOCK_VREAD_CASE_WRITE;
				passed++;
			} else {
				gta4l_vread_failure(&failCase, &failStatus,
				    &failBlock, &failActual, &reason, &statuses,
				    GTA4L_EMMC_BLOCK_VREAD_CASE_WRITE, status,
				    0u, 0u,
				    GTA4L_EMMC_BLOCK_VREAD_REASON_WRITE);
			}
		}
	}
	/* The three owner exports must resolve the published OS volume and
	 * reproduce the cached envelope SHA-384. */
	exports = 0u;
	path[0] = 0;
	if (native_verified_block_volume_device(osUuid, &device, path,
	    sizeof(path))) {
		exports |= 1u;
	}
	if (((exports & 1u) != 0u) &&
	    native_verified_block_root_authorized(device)) {
		exports |= 2u;
	}
	if (((exports & 2u) != 0u) && (osState != nullptr) &&
	    native_verified_block_manifest_sha384(device, osUuid, digest) &&
	    (memcmp(digest, osState->manifest_sha384, sizeof(digest)) == 0)) {
		exports |= 4u;
	}
	if (exports == 7u) {
		mask |= 1u << GTA4L_EMMC_BLOCK_VREAD_CASE_EXPORT;
		passed++;
	} else {
		gta4l_vread_failure(&failCase, &failStatus, &failBlock,
		    &failActual, &reason, &statuses,
		    GTA4L_EMMC_BLOCK_VREAD_CASE_EXPORT, kIOReturnError,
		    0u, 0u, GTA4L_EMMC_BLOCK_VREAD_REASON_EXPORT);
	}
done:
	if (buffer != nullptr) {
		IOFreeAligned(buffer, 32768u);
	}
	for (index = 0; index < 2u; index++) {
		if (whole[index] != nullptr) {
			whole[index]->close(this, 0);
		}
	}
	gta4l_emmc_block_sha256_final(&caseSha, caseDigest);
	gta4l_emmc_block_sha256_final(&seqSha, seqDigest);
	if (reason == GTA4L_EMMC_BLOCK_VREAD_REASON_NONE) {
		reason = 0u;
	}
	IOLockLock(reportLock);
	report.vread = 1u;
	report.vread_cases = GTA4L_EMMC_BLOCK_VREAD_CASES;
	report.vread_passed = passed;
	report.vread_failed = GTA4L_EMMC_BLOCK_VREAD_CASES - passed;
	report.vread_reason = reason;
	report.vread_mask = mask;
	report.vread_windows = windows;
	report.vread_msize = msize;
	report.vread_mwhole = mwhole;
	report.vread_case_status = statuses;
	report.vread_mdiag[0] = targetDiag[0];
	report.vread_mdiag[1] = targetDiag[1];
	report.vread_spans = spans;
	report.vread_mismatches = 0u;
	report.vread_write = writeRefused;
	report.vread_exports = exports;
	report.vread_seq_ms = seqMs;
	report.vread_seq_bytes = seqBytes;
	report.vread_fail_case = failCase;
	report.vread_fail_status = failStatus;
	report.vread_fail_block = failBlock;
	report.vread_fail_actual = failActual;
	memcpy(report.vread_digest, caseDigest, 16u);
	memcpy(report.vread_seq_digest, seqDigest, 16u);
	IOLockUnlock(reportLock);
	return report.vread_failed == 0u;
}

extern "C" void
native_verified_root_probe(void)
{
	IOLog("GTA4L-EMMC P5 ROOT: offline-owner-root-check is covered by "
	    "gta4l-emmc-verify=1\n");
}
#else
extern "C" int native_verified_block_root_authorized(dev_t)
{
	return 0;
}

extern "C" int native_verified_block_volume_device(const char *, dev_t *,
    char *, size_t)
{
	return 0;
}

extern "C" int native_verified_block_manifest_sha384(dev_t, const char *,
    uint8_t digest[48])
{
	if (digest != nullptr) {
		bzero(digest, 48u);
	}
	return 0;
}
#endif
