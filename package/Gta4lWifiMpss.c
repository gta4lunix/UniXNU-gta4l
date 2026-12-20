// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * gta4l WCN3990 Wi-Fi W1 read-only SMEM/SMMU/TZ-PAS probe.
 *
 * Started once from bsd_init only when the boot argument gta4l-wifi=1 is
 * present (default off). The probe maps SMEM and the apps SMMU window,
 * parses only the SMEM global and APPS<->MODEM partitions, prints the
 * SMP2P inbound item and any pre-existing GLINK items, scans the SMMU
 * SMR/S2CR/CB state for the WLAN stream 0x1a0 and asks TrustZone
 * whether PAS is available and supports pas-id 4.
 *
 * No MMIO store is made, no SMMU/RPM/PON/IMEM/TCSR register is written,
 * no ADSP/SLPI/CDSP SMEM partition is read, no MPSS image is loaded and
 * no reset or boot of the modem is attempted.
 */
#include <sys/types.h>
#include <pexpert/pexpert.h>
#include <machine/machine_routines.h>
#include <kern/thread.h>
#include <kern/debug.h>
#include <kern/clock.h>
#include <string.h>

#include "Gta4lWifiCore.h"

#define GTA4L_WIFI_ARG "gta4l-wifi"

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern void IOSleep(unsigned int milliseconds);
extern void thread_terminate(thread_t thread);
extern void gta4l_log_flush_now(void);
extern void *IOMallocAligned(vm_size_t size, vm_size_t alignment);
extern void IOFreeAligned(void *address, vm_size_t size);
extern void *IOMallocContiguous(vm_size_t size, vm_size_t alignment,
    uint64_t *physicalAddress);
extern void IOFreeContiguous(void *address, vm_size_t size);
extern void FlushPoC_DcacheRegion(vm_offset_t address, size_t length);
extern int gta4l_emmc_wifi_ready(void);
extern int gta4l_emmc_wifi_read(uint64_t firstSector, uint32_t sectors,
    void *destination);

#define GTA4L_WIFI_LOG(fmt, ...) do { \
	kprintf("GTA4L-WIFI " fmt "\n", ##__VA_ARGS__); \
	gta4l_log_flush_now(); \
} while (0)
/* Routine protocol traces stay out of the synchronous log flush path. */
#define GTA4L_WIFI_TRACE(fmt, ...) \
	kprintf("GTA4L-WIFI " fmt "\n", ##__VA_ARGS__)

void gta4l_wifi_probe_start(void);

static int gta4l_wifi_probe_ran;

struct wp_smem_mapping {
	uintptr_t base;
};

struct wp_smc_result {
	int64_t x0;
	uint64_t x1;
	uint64_t x2;
	uint64_t x3;
	uint64_t x6;
};

static inline uint32_t
wp_read32(uintptr_t base, uint32_t offset)
{
	return *(volatile uint32_t *)(base + offset);
}

static inline uint64_t
wp_read64(uintptr_t base, uint32_t offset)
{
	uint64_t low = wp_read32(base, offset);
	uint64_t high = wp_read32(base, offset + 4u);

	return low | (high << 32);
}

/* Strict-alignment-safe SMEM reader: word loads from the mapped window. */
static int
wp_smem_read(void *context, uint32_t offset, void *destination, uint32_t bytes)
{
	const struct wp_smem_mapping *mapping = context;
	uint8_t *out = destination;
	uint32_t i = 0u;

	if (mapping == NULL || mapping->base == 0u || destination == NULL ||
	    offset > GTA4L_WIFI_SMEM_SIZE ||
	    bytes > GTA4L_WIFI_SMEM_SIZE - offset) {
		return -1;
	}
	while (i < bytes) {
		uint32_t at = offset + i;
		uint32_t word = wp_read32(mapping->base, at & ~3u);
		unsigned int lane = at & 3u;

#if defined(__aarch64__)
		__asm__ volatile("dmb sy" ::: "memory");
#else
		__asm__ volatile("" ::: "memory");
#endif
		while (i < bytes && lane < 4u) {
			out[i++] = (uint8_t)(word >> (8u * lane));
			lane++;
		}
	}
	return 0;
}

static struct wp_smc_result
wp_smc_once(uint64_t function, uint64_t a1, uint64_t a2, uint64_t a3,
    uint64_t a4, uint64_t a5, uint64_t a6)
{
	struct wp_smc_result result;

#if defined(__aarch64__)
	{
		register uint64_t x0 __asm__("x0") = function;
		register uint64_t x1 __asm__("x1") = a1;
		register uint64_t x2 __asm__("x2") = a2;
		register uint64_t x3 __asm__("x3") = a3;
		register uint64_t x4 __asm__("x4") = a4;
		register uint64_t x5 __asm__("x5") = a5;
		register uint64_t x6 __asm__("x6") = a6;
		register uint64_t x7 __asm__("x7") = 0;

		__asm__ volatile("smc #0"
		    : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4),
		    "+r"(x5), "+r"(x6), "+r"(x7)
		    :
		    : "x8", "x9", "x10", "x11", "x12", "x13", "x14",
		    "x15", "x16", "x17", "memory");
		result.x0 = (int64_t)x0;
		result.x1 = x1;
		result.x2 = x2;
		result.x3 = x3;
		result.x6 = x6;
	}
#else
	(void)function;
	(void)a1;
	(void)a2;
	(void)a3;
	(void)a4;
	(void)a5;
	(void)a6;
	result.x0 = -1;
	result.x1 = 0;
	result.x2 = 0;
	result.x3 = 0;
	result.x6 = 0;
#endif
	return result;
}

/* Read-only SCM call with the Arm SMCCC interrupted-session resume and
 * the busy pause. Only information and PAS-supported queries use this. */
static struct wp_smc_result
wp_scm_call(const struct gta4l_wifi_scm_call *call)
{
	struct wp_smc_result result;
	unsigned int busy;
	unsigned int resumes;

	result.x0 = GTA4L_WIFI_SCM_BUSY;
	result.x1 = 0;
	result.x2 = 0;
	result.x3 = 0;
	result.x6 = 0;
	for (busy = 0u; busy < 20u; busy++) {
		uint64_t function = call->function;
		uint64_t session = 0;

		resumes = 0u;
		for (;;) {
			result = wp_smc_once(function, call->arginfo,
			    call->args[0], call->args[1], call->args[2],
			    call->args[3], session);
			if (result.x0 != GTA4L_WIFI_SCM_INTERRUPTED) {
				break;
			}
			resumes++;
			if (resumes > 200000u) {
				break;
			}
			function = (uint64_t)GTA4L_WIFI_SCM_INTERRUPTED;
			session = result.x6;
		}
		if (result.x0 != GTA4L_WIFI_SCM_BUSY) {
			break;
		}
		IOSleep(30);
	}
	return result;
}

static void
wp_probe_smem(uintptr_t base)
{
	static const uint16_t glink_ids[3] = {
		GTA4L_WIFI_GLINK_ITEM_DESC, GTA4L_WIFI_GLINK_ITEM_TX,
		GTA4L_WIFI_GLINK_ITEM_RX
	};
	struct wp_smem_mapping mapping;
	struct gta4l_wifi_smem_reader reader;
	struct gta4l_wifi_smem_layout layout;
	struct gta4l_wifi_smem_item item = { 0, 0 };
	struct gta4l_wifi_smp2p_state state;
	struct gta4l_wifi_glink_descriptor descriptor;
	struct gta4l_wifi_smem_item items[3] = { { 0, 0 }, { 0, 0 },
	    { 0, 0 } };
	int gstatus[3];
	const char *where = "none";
	unsigned int i;
	int status;

	mapping.base = base;
	reader.context = &mapping;
	reader.bytes = GTA4L_WIFI_SMEM_SIZE;
	reader.read = wp_smem_read;
	status = gta4l_wifi_smem_parse_layout(&reader, &layout);
	GTA4L_WIFI_LOG("smem status=%d entries=%u", status, layout.count);
	if (status != GTA4L_WIFI_OK) {
		return;
	}
	if (layout.has_global != 0u) {
		GTA4L_WIFI_LOG("smem-global host=%u/%u off=0x%x size=0x%x "
		    "uncached=0x%x cached=0x%x line=%u",
		    layout.global.host0, layout.global.host1,
		    layout.global.offset, layout.global.bytes,
		    layout.global.uncached, layout.global.cached,
		    layout.global.cacheline);
	} else {
		GTA4L_WIFI_LOG("smem-global absent");
	}
	if (layout.has_modem != 0u) {
		GTA4L_WIFI_LOG("smem-modem host=%u/%u off=0x%x size=0x%x "
		    "uncached=0x%x cached=0x%x line=%u",
		    layout.modem.host0, layout.modem.host1,
		    layout.modem.offset, layout.modem.bytes,
		    layout.modem.uncached, layout.modem.cached,
		    layout.modem.cacheline);
	} else {
		GTA4L_WIFI_LOG("smem-modem absent");
	}

	status = GTA4L_WIFI_ABSENT;
	if (layout.has_global != 0u) {
		where = "global";
		status = gta4l_wifi_smem_find_item(&reader, &layout,
		    GTA4L_WIFI_SMEM_HOST_GLOBAL,
		    GTA4L_WIFI_SMEM_HOST_GLOBAL,
		    GTA4L_WIFI_SMP2P_ITEM_IN, &item);
	}
	if (status == GTA4L_WIFI_ABSENT && layout.has_modem != 0u) {
		where = "modem";
		status = gta4l_wifi_smem_find_item(&reader, &layout,
		    GTA4L_WIFI_SMEM_HOST_MODEM,
		    GTA4L_WIFI_SMEM_HOST_APPS,
		    GTA4L_WIFI_SMP2P_ITEM_IN, &item);
	}
	GTA4L_WIFI_LOG("smem-smp2p item=%u where=%s status=%d off=0x%x "
	    "size=0x%x", GTA4L_WIFI_SMP2P_ITEM_IN, where, status,
	    item.offset, item.bytes);
	if (status == GTA4L_WIFI_OK) {
		status = gta4l_wifi_smp2p_parse_inbound(&reader, &item,
		    &state);
		if (status == GTA4L_WIFI_OK) {
			GTA4L_WIFI_LOG("smp2p version=%u features=0x%x "
			    "flags=0x%x entries=%u slave=%u state=0x%x",
			    state.version, state.features, state.flags,
			    state.valid, state.has_slave, state.state);
		} else {
			GTA4L_WIFI_LOG("smp2p status=%d", status);
		}
	}

	for (i = 0u; i < 3u; i++) {
		gstatus[i] = GTA4L_WIFI_ABSENT;
		if (layout.has_modem != 0u) {
			gstatus[i] = gta4l_wifi_smem_find_item(&reader,
			    &layout, GTA4L_WIFI_SMEM_HOST_MODEM,
			    GTA4L_WIFI_SMEM_HOST_APPS, glink_ids[i],
			    &items[i]);
		}
		GTA4L_WIFI_LOG("smem-glink item=%u status=%d off=0x%x "
		    "size=0x%x", glink_ids[i], gstatus[i], items[i].offset,
		    items[i].bytes);
	}
	if (gstatus[0] == GTA4L_WIFI_OK &&
	    items[0].bytes >= GTA4L_WIFI_GLINK_DESC_BYTES) {
		uint8_t raw[GTA4L_WIFI_GLINK_DESC_BYTES];

		if (reader.read(reader.context, items[0].offset, raw,
		    sizeof(raw)) == 0 &&
		    gta4l_wifi_glink_descriptor_parse(raw, sizeof(raw),
		    gstatus[1] == GTA4L_WIFI_OK ? items[1].bytes : 0u,
		    gstatus[2] == GTA4L_WIFI_OK ? items[2].bytes : 0u,
		    &descriptor) == GTA4L_WIFI_OK) {
			GTA4L_WIFI_LOG("glink-desc tx-tail=%u tx-head=%u "
			    "rx-tail=%u rx-head=%u bounded=%u",
			    descriptor.tx_tail, descriptor.tx_head,
			    descriptor.rx_tail, descriptor.rx_head,
			    descriptor.bounded);
		}
	}
}

static void
wp_probe_smmu(uintptr_t base)
{
	struct gta4l_wifi_smmu_scan scan;
	uint32_t scr0;
	uint32_t id0;
	uint32_t id1;
	uint32_t id2;
	uint32_t gfsr;
	uint32_t gfsynr0;
	uint32_t i;
	int status;

	scr0 = wp_read32(base, GTA4L_WIFI_SMMU_REG_SCR0);
	id0 = wp_read32(base, GTA4L_WIFI_SMMU_REG_ID0);
	id1 = wp_read32(base, GTA4L_WIFI_SMMU_REG_ID1);
	id2 = wp_read32(base, GTA4L_WIFI_SMMU_REG_ID2);
	gfsr = wp_read32(base, GTA4L_WIFI_SMMU_REG_GFSR);
	gfsynr0 = wp_read32(base, GTA4L_WIFI_SMMU_REG_GFSYNR0);
	GTA4L_WIFI_LOG("smmu-hdr scr0=%08x id0=%08x id1=%08x id2=%08x "
	    "gfsr=%08x gfsynr0=%08x", scr0, id0, id1, id2, gfsr, gfsynr0);
	status = gta4l_wifi_smmu_scan_init(&scan, scr0, id0, id1, id2);
	GTA4L_WIFI_LOG("smmu-layout status=%d valid=%u smr=%u cb=%u "
	    "pgshift=%u numpage=%u gr1=0x%x", status, scan.layout_valid,
	    scan.nsmrg, scan.numcb, scan.pgshift, scan.numpage,
	    scan.gr1_offset);
	if (status != GTA4L_WIFI_OK) {
		return;
	}
	for (i = 0u; i < scan.nsmrg; i++) {
		uint32_t smr = wp_read32(base,
		    GTA4L_WIFI_SMMU_REG_SMR(i));
		uint32_t s2cr = wp_read32(base,
		    GTA4L_WIFI_SMMU_REG_S2CR(i));

		gta4l_wifi_smmu_scan_smr(&scan, i, smr, s2cr);
	}
	if (scan.layout_valid != 0u) {
		for (i = 0u; i < scan.numcb; i++) {
			uint32_t cbar = wp_read32(base,
			    scan.gr1_offset +
			    GTA4L_WIFI_SMMU_GR1_CBAR(i));
			uint32_t cba2r = wp_read32(base,
			    scan.gr1_offset +
			    GTA4L_WIFI_SMMU_GR1_CBA2R(i));
			uint32_t cb_base = gta4l_wifi_smmu_scan_cb_base(
			    &scan, i);
			uint32_t sctlr = wp_read32(base,
			    cb_base + GTA4L_WIFI_SMMU_CB_SCTLR);

			gta4l_wifi_smmu_scan_cb(&scan, i, cbar, cba2r,
			    sctlr);
		}
	}
	gta4l_wifi_smmu_scan_finish(&scan);
	GTA4L_WIFI_LOG("smmu-scan valid=%u matches=%u free-smr=%d "
	    "free-s2cr=0x%x free-cb=%d cbs=%u", scan.valid_smrs,
	    scan.matching_smrs, (int)scan.free_smr, scan.free_smr_s2cr,
	    (int)scan.free_cb, scan.cb_scanned);
	if (scan.matching_smrs != 0u) {
		GTA4L_WIFI_LOG("smmu-match index=%u smr=%08x s2cr=%08x "
		    "type=%u cb=%u", scan.match_index, scan.match_smr,
		    scan.match_s2cr, scan.match_type, scan.match_cb);
		if (scan.layout_valid != 0u &&
		    scan.match_cb < scan.numcb) {
			uint32_t cb = scan.match_cb;
			uint32_t cb_base = gta4l_wifi_smmu_scan_cb_base(
			    &scan, cb);
			uint32_t cbar = wp_read32(base,
			    scan.gr1_offset +
			    GTA4L_WIFI_SMMU_GR1_CBAR(cb));
			uint32_t cba2r = wp_read32(base,
			    scan.gr1_offset +
			    GTA4L_WIFI_SMMU_GR1_CBA2R(cb));
			uint32_t sctlr = wp_read32(base,
			    cb_base + GTA4L_WIFI_SMMU_CB_SCTLR);
			uint32_t tcr2 = wp_read32(base,
			    cb_base + GTA4L_WIFI_SMMU_CB_TCR2);
			uint64_t ttbr0 = wp_read64(base,
			    cb_base + GTA4L_WIFI_SMMU_CB_TTBR0);
			uint32_t tcr = wp_read32(base,
			    cb_base + GTA4L_WIFI_SMMU_CB_TCR);
			uint32_t mair0 = wp_read32(base,
			    cb_base + GTA4L_WIFI_SMMU_CB_MAIR0);
			uint32_t fsr = wp_read32(base,
			    cb_base + GTA4L_WIFI_SMMU_CB_FSR);
			uint64_t far = wp_read64(base,
			    cb_base + GTA4L_WIFI_SMMU_CB_FAR);
			uint32_t fsynr0 = wp_read32(base,
			    cb_base + GTA4L_WIFI_SMMU_CB_FSYNR0);

			GTA4L_WIFI_LOG("smmu-match-cb cb=%u cbar=%08x "
			    "cba2r=%08x sctlr=%08x tcr2=%08x tcr=%08x "
			    "mair0=%08x fsr=%08x fsynr0=%08x "
			    "ttbr0=0x%llx far=0x%llx", cb, cbar, cba2r,
			    sctlr, tcr2, tcr, mair0, fsr, fsynr0,
			    (unsigned long long)ttbr0,
			    (unsigned long long)far);
		}
	}
}

static void
wp_probe_scm(void)
{
	struct gta4l_wifi_scm_call call;
	struct wp_smc_result result;
	uint32_t supported;

	gta4l_wifi_scm_is_call_available(GTA4L_WIFI_SCM_SVC_PIL,
	    GTA4L_WIFI_SCM_PAS_IS_SUPPORTED, &call);
	result = wp_scm_call(&call);
	GTA4L_WIFI_LOG("tz info-pil-supported fn=0x%llx arg=0x%llx "
	    "status=%d result=0x%llx avail=%u",
	    (unsigned long long)call.function,
	    (unsigned long long)call.args[0], (int)result.x0,
	    (unsigned long long)result.x1,
	    (unsigned int)gta4l_wifi_scm_result_supported(result.x0,
	    result.x1));

	gta4l_wifi_scm_is_call_available(GTA4L_WIFI_SCM_SVC_PIL,
	    GTA4L_WIFI_SCM_PAS_AUTH_AND_RESET, &call);
	result = wp_scm_call(&call);
	GTA4L_WIFI_LOG("tz info-pil-auth fn=0x%llx arg=0x%llx "
	    "status=%d result=0x%llx avail=%u",
	    (unsigned long long)call.function,
	    (unsigned long long)call.args[0], (int)result.x0,
	    (unsigned long long)result.x1,
	    (unsigned int)gta4l_wifi_scm_result_supported(result.x0,
	    result.x1));

	gta4l_wifi_scm_is_call_available(GTA4L_WIFI_SCM_SVC_MP,
	    GTA4L_WIFI_SCM_MP_SHM_BRIDGE_ENABLE, &call);
	result = wp_scm_call(&call);
	GTA4L_WIFI_LOG("tz info-shmbridge-enable fn=0x%llx arg=0x%llx "
	    "status=%d result=0x%llx avail=%u",
	    (unsigned long long)call.function,
	    (unsigned long long)call.args[0], (int)result.x0,
	    (unsigned long long)result.x1,
	    (unsigned int)gta4l_wifi_scm_result_supported(result.x0,
	    result.x1));

	gta4l_wifi_scm_is_call_available(GTA4L_WIFI_SCM_SVC_PIL,
	    GTA4L_WIFI_SCM_PAS_IS_SUPPORTED, &call);
	result = wp_scm_call(&call);
	if (gta4l_wifi_scm_result_supported(result.x0, result.x1) == 0) {
		GTA4L_WIFI_LOG("tz pas-supported id=%u skipped=info-unavailable",
		    GTA4L_WIFI_MPSS_PAS_ID);
		return;
	}
	gta4l_wifi_scm_pas_supported(GTA4L_WIFI_MPSS_PAS_ID, &call);
	result = wp_scm_call(&call);
	supported = (uint32_t)gta4l_wifi_scm_result_supported(result.x0,
	    result.x1);
	GTA4L_WIFI_LOG("tz pas-supported id=%u fn=0x%llx status=%d "
	    "result=0x%llx supported=%u", GTA4L_WIFI_MPSS_PAS_ID,
	    (unsigned long long)call.function, (int)result.x0,
	    (unsigned long long)result.x1, supported);
}

/* ---- W2 MPSS boot: RPM votes, modem firmware and TZ PAS ---------------- */
extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);
extern void ml_io_unmap(vm_offset_t, vm_size_t);
#define WP_W2_BOUNCE_BYTES 65536u
#define WP_W2_META_BYTES 16384u
#define WP_W2_RPM_WAIT_MS 3000u
#define WP_W2_VOTE_WAIT_MS 2000u
#define WP_W2_MPSS_WAIT_MS 10000u
#define WP_W2_POLL_MS 10u
#define WP_W2_MPSS_POLL_MS 100u

#define WP_W2_FW_SLOTS 2u
struct wp_fw_read {
	uint8_t *bounce;
	uint64_t cached_block[WP_W2_FW_SLOTS];
	uint32_t reads;
	uint32_t read_logs;
	uint8_t valid_mask;
	uint8_t last_slot;
};

struct wp_w2_state {
	uintptr_t smem;
	uintptr_t rpm;
	uintptr_t apcs;
	uintptr_t modem;
	struct wp_smem_mapping smem_mapping;
	struct gta4l_wifi_smem_reader smem_reader;
	struct gta4l_wifi_smem_write_io smem_writer;
	struct gta4l_wifi_smem_layout smem_layout;
	struct wp_fw_read fw;
	/* FAT mount stores a pointer to this I/O; it must outlive firmware(). */
	struct gta4l_wifi_block_io io;
	struct gta4l_wifi_fat_fs fat;
	struct gta4l_wifi_mdt_image mdt;
	uint8_t *meta;
	uint64_t meta_pa;
	struct gta4l_wifi_rpm_glink glink;
	struct gta4l_wifi_rpm_io rpm_io;
	uint32_t rpm_msg_id;
	uint32_t rpm_responses;
	int32_t rpm_last_status;
	struct gta4l_wifi_rpm_response rpm_last;
};

static struct wp_w2_state wp_w2;

static inline void
wp_write32(uintptr_t base, uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)(base + offset) = value;
}

static void
wp_put32le(uint8_t *out, uint32_t value)
{
	out[0] = (uint8_t)value;
	out[1] = (uint8_t)(value >> 8);
	out[2] = (uint8_t)(value >> 16);
	out[3] = (uint8_t)(value >> 24);
}

static void
wp_dsb(void)
{
#if defined(__aarch64__)
	__asm__ volatile("dsb sy" ::: "memory");
#else
	__asm__ volatile("" ::: "memory");
#endif
}

static void
wp_apcs_kick(struct wp_w2_state *w2, unsigned int channel)
{
	if (w2->apcs == 0u || channel >= 32u) {
		return;
	}
	wp_dsb();
	wp_write32(w2->apcs, 8u, 1u << channel);
	wp_dsb();
}

static int
wp_fw_read_cb(void *context, uint64_t offset, void *destination,
    uint32_t bytes)
{
	struct wp_fw_read *fw = context;
	uint8_t *out = destination;

	if (fw == NULL || fw->bounce == NULL ||
	    (destination == NULL && bytes != 0u)) {
		return 1;
	}
	while (bytes != 0u) {
		uint64_t block = offset & ~(uint64_t)(WP_W2_BOUNCE_BYTES - 1u);
		uint32_t within = (uint32_t)(offset &
		    (WP_W2_BOUNCE_BYTES - 1u));
		uint32_t chunk = WP_W2_BOUNCE_BYTES - within;
		uint32_t slot;
		uint32_t bit;

		if (chunk > bytes) {
			chunk = bytes;
		}
		if ((fw->valid_mask & 1u) != 0u &&
		    fw->cached_block[0] == block) {
			slot = 0u;
		} else if ((fw->valid_mask & 2u) != 0u &&
		    fw->cached_block[1] == block) {
			slot = 1u;
		} else {
			int rc;

			if (fw->valid_mask == 0u) {
				slot = 0u;
			} else if (fw->valid_mask == 1u) {
				slot = 1u;
			} else if (fw->valid_mask == 2u) {
				slot = 0u;
			} else {
				slot = (uint32_t)(fw->last_slot ^ 1u);
			}
			bit = 1u << slot;
			rc = gta4l_emmc_wifi_read(
			    block / GTA4L_WIFI_SECTOR_BYTES,
			    WP_W2_BOUNCE_BYTES / GTA4L_WIFI_SECTOR_BYTES,
			    fw->bounce + slot * WP_W2_BOUNCE_BYTES);
			if (fw->read_logs < 8u) {
				GTA4L_WIFI_LOG("fw-read off=0x%llx "
				    "block=0x%llx rc=%d", offset,
				    (unsigned long long)block, rc);
				fw->read_logs++;
			}
			if (rc == 0) {
				fw->valid_mask &= (uint8_t)~bit;
				return 1;
			}
			fw->cached_block[slot] = block;
			fw->valid_mask |= (uint8_t)bit;
			fw->reads++;
		}
		fw->last_slot = (uint8_t)slot;
		memcpy(out, fw->bounce + slot * WP_W2_BOUNCE_BYTES + within,
		    chunk);
		out += chunk;
		offset += chunk;
		bytes -= chunk;
	}
	return 0;
}

static int
wp_smem_write_cb(void *context, uint32_t offset, const void *source,
    uint32_t bytes)
{
	struct wp_w2_state *w2 = context;
	const uint8_t *in = source;
	uint32_t i = 0u;

	if (w2 == NULL || w2->smem == 0u ||
	    (source == NULL && bytes != 0u) ||
	    offset > GTA4L_WIFI_SMEM_SIZE ||
	    bytes > GTA4L_WIFI_SMEM_SIZE - offset) {
		return -1;
	}
	while (i < bytes) {
		uint32_t at = offset + i;
		uint32_t word = wp_read32(w2->smem, at & ~3u);
		unsigned int lane = at & 3u;

		while (i < bytes && lane < 4u) {
			word = (word & ~(0xffu << (8u * lane))) |
			    ((uint32_t)in[i] << (8u * lane));
			i++;
			lane++;
		}
		wp_write32(w2->smem, at & ~3u, word);
	}
	wp_dsb();
	return 0;
}

static uint32_t
wp_rpm_read32_cb(void *context, uint32_t offset)
{
	struct wp_w2_state *w2 = context;

	if (w2 == NULL || w2->rpm == 0u || offset > 0x7000u - 4u) {
		return 0u;
	}
	return wp_read32(w2->rpm, offset);
}

static void
wp_rpm_write32_cb(void *context, uint32_t offset, uint32_t value)
{
	struct wp_w2_state *w2 = context;

	if (w2 != NULL && w2->rpm != 0u && offset <= 0x7000u - 4u) {
		wp_write32(w2->rpm, offset, value);
	}
}

static void
wp_rpm_kick_cb(void *context)
{
	struct wp_w2_state *w2 = context;

	if (w2 != NULL) {
		wp_apcs_kick(w2, GTA4L_WIFI_RPM_GLINK_CHANNEL);
	}
}

static void
wp_rpm_data_cb(void *context, const uint8_t *data, size_t length)
{
	struct wp_w2_state *w2 = context;
	struct gta4l_wifi_rpm_response response;
	int status;

	if (w2 == NULL) {
		return;
	}
	status = gta4l_wifi_rpm_parse_response(data, length, &response);
	w2->rpm_last_status = status;
	if (status == GTA4L_WIFI_OK) {
		w2->rpm_last = response;
	} else {
		memset(&w2->rpm_last, 0, sizeof(w2->rpm_last));
	}
	w2->rpm_responses++;
	GTA4L_WIFI_LOG("rpm-resp n=%u len=%u status=%d msg=%u ok=%u "
	    "absent=%u err=%u unk=%u", w2->rpm_responses,
	    (unsigned)length, status, w2->rpm_last.messages,
	    w2->rpm_last.success, w2->rpm_last.absent,
	    w2->rpm_last.remote_errors, w2->rpm_last.unknown);
	if (status != GTA4L_WIFI_OK && length >= 16u) {
		uint32_t w0 = (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
		    ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
		uint32_t w1 = (uint32_t)data[4] | ((uint32_t)data[5] << 8) |
		    ((uint32_t)data[6] << 16) | ((uint32_t)data[7] << 24);
		uint32_t w2v = (uint32_t)data[8] | ((uint32_t)data[9] << 8) |
		    ((uint32_t)data[10] << 16) | ((uint32_t)data[11] << 24);
		uint32_t w3 = (uint32_t)data[12] | ((uint32_t)data[13] << 8) |
		    ((uint32_t)data[14] << 16) | ((uint32_t)data[15] << 24);

		GTA4L_WIFI_LOG("rpm-resp-raw %08x %08x %08x %08x",
		    w0, w1, w2v, w3);
	}
}

static int
wp_w2_rpm_vote(struct wp_w2_state *w2, const char *label, uint32_t state,
    uint32_t type, uint32_t id, uint32_t key, uint32_t value)
{
	struct gta4l_wifi_rpm_value entry;
	uint8_t packet[GTA4L_WIFI_RPM_MAX_PACKET];
	size_t length;
	uint32_t before;
	uint32_t elapsed = 0u;
	int sent = 0;
	int got = 0;
	int status;
	int result = -1;

	entry.key = key;
	entry.value = value;
	length = gta4l_wifi_rpm_build(packet, sizeof(packet),
	    w2->rpm_msg_id++, state, type, id, &entry, 1u);
	if (length == 0u) {
		GTA4L_WIFI_LOG("rpm-vote %s build=0", label);
		return -1;
	}
	before = w2->rpm_responses;
	while (elapsed <= WP_W2_VOTE_WAIT_MS) {
		if (sent == 0) {
			status = gta4l_wifi_rpm_glink_poll(&w2->glink);
			if (status != GTA4L_WIFI_OK) {
				GTA4L_WIFI_LOG("rpm-vote %s poll=%d",
				    label, status);
				break;
			}
			if (w2->rpm_responses != before) {
				got = 1;
				break;
			}
			status = gta4l_wifi_rpm_glink_send(&w2->glink,
			    packet, length);
			if (status == GTA4L_WIFI_OK) {
				sent = 1;
			} else if (status != GTA4L_WIFI_IO) {
				GTA4L_WIFI_LOG("rpm-vote %s send=%d",
				    label, status);
				break;
			}
		} else {
			status = gta4l_wifi_rpm_glink_poll(&w2->glink);
			if (status != GTA4L_WIFI_OK) {
				GTA4L_WIFI_LOG("rpm-vote %s poll=%d",
				    label, status);
				break;
			}
			if (w2->rpm_responses != before) {
				got = 1;
				break;
			}
		}
		IOSleep(WP_W2_POLL_MS);
		elapsed += WP_W2_POLL_MS;
	}
	if (got != 0 && w2->rpm_last_status == GTA4L_WIFI_OK &&
	    w2->rpm_last.messages != 0u && w2->rpm_last.success != 0u &&
	    w2->rpm_last.absent == 0u &&
	    w2->rpm_last.remote_errors == 0u &&
	    w2->rpm_last.unknown == 0u) {
		result = 1;
	} else if (got != 0 && w2->rpm_last.absent != 0u) {
		result = 0;
	}
	GTA4L_WIFI_LOG("rpm-vote %s state=%u type=0x%x id=%u "
	    "key=0x%x value=%u sent=%d got=%d result=%d",
	    label, state, type, id, key, value, sent, got, result);
	return result;
}

static int
wp_w2_rpm_init(struct wp_w2_state *w2)
{
	uint8_t toc_raw[GTA4L_WIFI_RPM_TOC_SIZE];
	struct gta4l_wifi_rpm_toc toc;
	uint32_t i;
	uint32_t elapsed = 0u;
	int status;

	w2->rpm = (uintptr_t)ml_io_map(GTA4L_WIFI_RPM_MSG_RAM_BASE,
	    GTA4L_WIFI_RPM_MSG_RAM_SIZE);
	w2->apcs = (uintptr_t)ml_io_map(GTA4L_WIFI_APCS_GLB_BASE, 0x1000u);
	if (w2->rpm == 0u || w2->apcs == 0u) {
		GTA4L_WIFI_LOG("rpm map=0 msg=0x%x apcs=0x%x",
		    (unsigned)w2->rpm, (unsigned)w2->apcs);
		return 0;
	}
	for (i = 0u; i < GTA4L_WIFI_RPM_TOC_SIZE / 4u; i++) {
		uint32_t word = wp_read32(w2->rpm,
		    GTA4L_WIFI_RPM_MSG_RAM_SIZE -
		    GTA4L_WIFI_RPM_TOC_SIZE + i * 4u);

		wp_put32le(toc_raw + i * 4u, word);
	}
	status = gta4l_wifi_rpm_toc_parse(toc_raw, &toc);
	GTA4L_WIFI_LOG("rpm-toc status=%d tx=0x%x/%u rx=0x%x/%u",
	    status, toc.tx_offset, toc.tx_length, toc.rx_offset,
	    toc.rx_length);
	if (status != GTA4L_WIFI_OK) {
		return 0;
	}
	w2->rpm_io.context = w2;
	w2->rpm_io.read32 = wp_rpm_read32_cb;
	w2->rpm_io.write32 = wp_rpm_write32_cb;
	w2->rpm_io.kick = wp_rpm_kick_cb;
	status = gta4l_wifi_rpm_glink_init(&w2->glink, &w2->rpm_io,
	    &toc);
	GTA4L_WIFI_LOG("rpm-glink init=%d", status);
	if (status != GTA4L_WIFI_OK) {
		return 0;
	}
	w2->glink.data_cb = wp_rpm_data_cb;
	w2->glink.data_context = w2;
	w2->rpm_msg_id = 1u;
	status = gta4l_wifi_rpm_glink_start(&w2->glink);
	GTA4L_WIFI_LOG("rpm-glink version-send=%d", status);
	if (status != GTA4L_WIFI_OK) {
		return 0;
	}
	status = gta4l_wifi_rpm_glink_open(&w2->glink,
	    GTA4L_WIFI_RPM_GLINK_LCID, "rpm_requests");
	GTA4L_WIFI_LOG("rpm-glink open-send=%d", status);
	if (status != GTA4L_WIFI_OK) {
		return 0;
	}
	while (elapsed <= WP_W2_RPM_WAIT_MS) {
		status = gta4l_wifi_rpm_glink_poll(&w2->glink);
		if (status != GTA4L_WIFI_OK) {
			GTA4L_WIFI_LOG("rpm-glink poll=%d", status);
			return 0;
		}
		if (w2->glink.channel_up != 0u) {
			break;
		}
		IOSleep(WP_W2_POLL_MS);
		elapsed += WP_W2_POLL_MS;
	}
	GTA4L_WIFI_LOG("rpm-up=%u version=%u/%u open-ack=%u "
	    "remote-open=%u lcid=%u rcid=%u cmds=%u rx=%u tx=%u "
	    "kicks=%u elapsed=%u status=%d",
	    w2->glink.channel_up, w2->glink.version_acked,
	    w2->glink.remote_version_seen, w2->glink.open_ack_received,
	    w2->glink.remote_open_received, w2->glink.lcid,
	    w2->glink.rcid, w2->glink.rx_commands,
	    w2->glink.rx_packets, w2->glink.tx_packets,
	    w2->glink.kick_count, elapsed, status);
	if (w2->glink.channel_up == 0u) {
		return 0;
	}
	return 1;
}

static int
wp_w2_rpm_votes(struct wp_w2_state *w2)
{
	static const uint32_t ldos[4] = {
		GTA4L_WIFI_RPM_LDO_L8, GTA4L_WIFI_RPM_LDO_L16,
		GTA4L_WIFI_RPM_LDO_L17, GTA4L_WIFI_RPM_LDO_L23
	};
	int critical = 1;
	int result;
	unsigned int i;

	result = wp_w2_rpm_vote(w2, "xo-active",
	    GTA4L_WIFI_RPM_STATE_ACTIVE, GTA4L_WIFI_RPM_RES_MISC_CLK,
	    GTA4L_WIFI_RPM_RES_ID_XO, GTA4L_WIFI_RPM_KEY_ENABLE, 1u);
	if (result != 1) {
		critical = 0;
	}
	result = wp_w2_rpm_vote(w2, "xo-sleep",
	    GTA4L_WIFI_RPM_STATE_SLEEP, GTA4L_WIFI_RPM_RES_MISC_CLK,
	    GTA4L_WIFI_RPM_RES_ID_XO, GTA4L_WIFI_RPM_KEY_ENABLE, 1u);
	if (result != 1) {
		critical = 0;
	}
	(void)wp_w2_rpm_vote(w2, "cx-sw-active",
	    GTA4L_WIFI_RPM_STATE_ACTIVE, GTA4L_WIFI_RPM_RES_RWCX,
	    GTA4L_WIFI_RPM_RES_ID_CX, GTA4L_WIFI_RPM_KEY_SWEN, 1u);
	result = wp_w2_rpm_vote(w2, "cx-level-active",
	    GTA4L_WIFI_RPM_STATE_ACTIVE, GTA4L_WIFI_RPM_RES_RWCX,
	    GTA4L_WIFI_RPM_RES_ID_CX, GTA4L_WIFI_RPM_KEY_LEVEL,
	    GTA4L_WIFI_RPM_LEVEL_CX);
	if (result != 1) {
		critical = 0;
	}
	(void)wp_w2_rpm_vote(w2, "cx-level-sleep",
	    GTA4L_WIFI_RPM_STATE_SLEEP, GTA4L_WIFI_RPM_RES_RWCX,
	    GTA4L_WIFI_RPM_RES_ID_CX, GTA4L_WIFI_RPM_KEY_LEVEL,
	    GTA4L_WIFI_RPM_LEVEL_CX);
	for (i = 0u; i < 4u; i++) {
		(void)wp_w2_rpm_vote(w2, "ldo-active",
		    GTA4L_WIFI_RPM_STATE_ACTIVE, GTA4L_WIFI_RPM_RES_LDOA,
		    ldos[i], GTA4L_WIFI_RPM_KEY_SWEN, 1u);
	}
	return critical;
}

static int
wp_w2_smp2p_init(struct wp_w2_state *w2)
{
	uint8_t payload[GTA4L_WIFI_SMP2P_ITEM_BYTES];
	struct gta4l_wifi_smem_item item;
	size_t length;
	int status;

	length = gta4l_wifi_smp2p_build_outbound(payload,
	    sizeof(payload), GTA4L_WIFI_SMEM_HOST_APPS,
	    GTA4L_WIFI_SMEM_HOST_MODEM, "master-kernel",
	    GTA4L_WIFI_SMP2P_VERSION,
	    GTA4L_WIFI_SMP2P_FEATURE_SSR_ACK);
	if (length != sizeof(payload)) {
		GTA4L_WIFI_LOG("smp2p build=0");
		return 0;
	}
	status = gta4l_wifi_smem_alloc_uncached(&w2->smem_reader,
	    &w2->smem_writer, &w2->smem_layout,
	    GTA4L_WIFI_SMEM_HOST_APPS, GTA4L_WIFI_SMEM_HOST_MODEM,
	    GTA4L_WIFI_SMP2P_ITEM_OUT, payload, (uint32_t)length, &item);
	GTA4L_WIFI_LOG("smp2p out item=%u status=%d off=0x%x "
	    "size=0x%x payload=%u", GTA4L_WIFI_SMP2P_ITEM_OUT, status,
	    item.offset, item.bytes, (unsigned)length);
	if (status != GTA4L_WIFI_OK) {
		return 0;
	}
	status = gta4l_wifi_smem_parse_layout(&w2->smem_reader,
	    &w2->smem_layout);
	GTA4L_WIFI_LOG("smp2p relayout=%d entries=%u", status,
	    w2->smem_layout.count);
	if (status != GTA4L_WIFI_OK) {
		return 0;
	}
	wp_apcs_kick(w2, GTA4L_WIFI_SMP2P_GLINK_CHANNEL);
	return 1;
}

static int
wp_w2_pas_call(const struct gta4l_wifi_scm_call *call, const char *label,
    int *ok)
{
	struct wp_smc_result result;

	result = wp_scm_call(call);
	*ok = gta4l_wifi_scm_call_ok(result.x0, result.x1);
	GTA4L_WIFI_LOG("%s fn=0x%llx arginfo=0x%llx status=%d "
	    "result=0x%llx ok=%d", label,
	    (unsigned long long)call->function,
	    (unsigned long long)call->arginfo, (int)result.x0,
	    (unsigned long long)result.x1, *ok);
	return *ok;
}

static void
wp_w2_segment_name(uint32_t index, char name[16], char path[24])
{
	static const char prefix[] = "modem.b";
	static const char dir[] = "image/";
	unsigned int i;

	memcpy(name, prefix, 7u);
	name[7] = (char)('0' + (index / 10u));
	name[8] = (char)('0' + (index % 10u));
	name[9] = '\0';
	memcpy(path, dir, 6u);
	for (i = 0u; i < 10u; i++) {
		path[6u + i] = name[i];
	}
	path[16] = '\0';
}

static int
wp_w2_firmware(struct wp_w2_state *w2)
{
	static const char mdt_path[] = "image/modem.mdt";
	const struct gta4l_wifi_firmware_pin *mdt_pin;
	const struct gta4l_wifi_firmware_pin *loaded[
	    GTA4L_WIFI_MDT_MAX_SEGMENTS];
	uint32_t loaded_count = 0u;
	struct gta4l_wifi_gpt_partition partition;
	struct gta4l_wifi_scm_call call;
	uint64_t partition_bytes;
	uint32_t bytes = 0u;
	uint32_t i;
	int ok = 0;
	int status;

	{
		uint32_t waited = 0u;

		while (gta4l_emmc_wifi_ready() == 0 &&
		    waited <= 5000u) {
			IOSleep(50);
			waited += 50u;
		}
		if (gta4l_emmc_wifi_ready() == 0) {
			GTA4L_WIFI_LOG("fw emmc-wait=%u timeout", waited);
			return 0;
		}
		GTA4L_WIFI_LOG("fw emmc-wait=%u", waited);
	}
	w2->fw.bounce = IOMallocAligned(
	    WP_W2_BOUNCE_BYTES * WP_W2_FW_SLOTS, 4096u);
	if (w2->fw.bounce == NULL) {
		GTA4L_WIFI_LOG("fw bounce=0");
		return 0;
	}
	w2->fw.reads = 0u;
	w2->fw.valid_mask = 0u;
	w2->fw.last_slot = 0u;
	w2->io.context = &w2->fw;
	w2->io.bytes = 0u;
	w2->io.read = wp_fw_read_cb;
	status = gta4l_wifi_gpt_find(&w2->io, "modem", &partition);
	if (status == GTA4L_WIFI_OK) {
		partition_bytes = (partition.last_lba -
		    partition.first_lba + 1u) * partition.sector_size;
	} else {
		partition_bytes = 0u;
	}
	GTA4L_WIFI_LOG("fw-gpt status=%d first=%llu last=%llu "
	    "bytes=%llu", status,
	    (unsigned long long)partition.first_lba,
	    (unsigned long long)partition.last_lba,
	    (unsigned long long)partition_bytes);
	if (status != GTA4L_WIFI_OK || partition_bytes == 0u) {
		return 0;
	}
	status = gta4l_wifi_fat_mount(&w2->io,
	    partition.first_lba * partition.sector_size,
	    partition_bytes, &w2->fat);
	GTA4L_WIFI_LOG("fw-fat status=%d fat32=%u cluster=%u "
	    "total=%u data=%u root=%u max=%u", status, w2->fat.fat32,
	    w2->fat.cluster_bytes, w2->fat.total_sectors,
	    w2->fat.data_start_sector, w2->fat.root_cluster,
	    w2->fat.max_cluster);
	if (status != GTA4L_WIFI_OK) {
		return 0;
	}
	mdt_pin = gta4l_wifi_modem_pin_find("modem.mdt");
	if (mdt_pin == NULL) {
		GTA4L_WIFI_LOG("fw mdt pin=0");
		return 0;
	}
	w2->meta = IOMallocContiguous(WP_W2_META_BYTES, 4096u,
	    &w2->meta_pa);
	if (w2->meta == NULL || w2->meta_pa == 0u) {
		GTA4L_WIFI_LOG("fw meta-alloc=0");
		return 0;
	}
	memset(w2->meta, 0, WP_W2_META_BYTES);
	status = gta4l_wifi_fat_read_pinned(&w2->fat, mdt_path,
	    w2->meta, WP_W2_META_BYTES, mdt_pin, &bytes);
	GTA4L_WIFI_LOG("fw-mdt status=%d bytes=%u pin=%u", status, bytes,
	    mdt_pin->bytes);
	if (status != GTA4L_WIFI_OK) {
		return 0;
	}
	status = gta4l_wifi_mdt_parse(w2->meta, bytes, &w2->mdt);
	GTA4L_WIFI_LOG("fw-mdt-parse status=%d segs=%u phdrs=%u "
	    "min=0x%x max=0x%x span=0x%x reloc=%u meta=%u hash=%u",
	    status, w2->mdt.segment_count, w2->mdt.phdr_count,
	    w2->mdt.min_paddr, w2->mdt.max_paddr, w2->mdt.span,
	    w2->mdt.relocatable, w2->mdt.metadata_bytes,
	    w2->mdt.hash_segment);
	if (status != GTA4L_WIFI_OK ||
	    w2->mdt.metadata_bytes != bytes) {
		return 0;
	}
	/* The 105 MiB modem window exceeds the 8 MiB io_submap used by
	 * ml_io_map, so map it through kernel_map instead. Load it with normal
	 * cacheable attributes (VM_WIMG_DEFAULT=2) so library memcpy/memset
	 * never touch device memory, then clean the D-cache before PAS reset. */
	w2->modem = (uintptr_t)ml_io_map_unmappable(
	    GTA4L_WIFI_MODEM_REGION_BASE, GTA4L_WIFI_MODEM_REGION_SIZE,
	    2u);
	if (w2->modem == 0u) {
		GTA4L_WIFI_LOG("fw modem-map=0");
		return 0;
	}
	GTA4L_WIFI_LOG("fw modem-map=ok span=0x%x",
	    GTA4L_WIFI_MODEM_REGION_SIZE);
	FlushPoC_DcacheRegion((vm_offset_t)(uintptr_t)w2->meta,
	    WP_W2_META_BYTES);
	wp_dsb();
	gta4l_wifi_scm_pas_init_image(GTA4L_WIFI_MPSS_PAS_ID,
	    w2->meta_pa, &call);
	if (wp_w2_pas_call(&call, "pas-init", &ok) == 0) {
		return 0;
	}
	if (w2->mdt.relocatable != 0u) {
		gta4l_wifi_scm_pas_mem_setup(GTA4L_WIFI_MPSS_PAS_ID,
		    GTA4L_WIFI_MODEM_REGION_BASE, w2->mdt.span, &call);
		if (wp_w2_pas_call(&call, "pas-mem-setup", &ok) == 0) {
			return 0;
		}
	}
	for (i = 0u; i < w2->mdt.segment_count; i++) {
		const struct gta4l_wifi_mdt_segment *segment =
		    &w2->mdt.segments[i];
		uint64_t offset = 0u;
		uint8_t *destination;
		char name[16];
		char path[24];
		const struct gta4l_wifi_firmware_pin *pin = NULL;
		uint32_t got = 0u;

		status = gta4l_wifi_mdt_segment_place(&w2->mdt,
		    segment->index, GTA4L_WIFI_MODEM_REGION_BASE,
		    GTA4L_WIFI_MODEM_REGION_SIZE, &offset);
		if (status != GTA4L_WIFI_OK) {
			GTA4L_WIFI_LOG("fw-seg idx=%u place=%d",
			    segment->index, status);
			return 0;
		}
		destination = (uint8_t *)w2->modem + (size_t)offset;
		if (segment->filesz != 0u) {
			wp_w2_segment_name(segment->index, name, path);
			pin = gta4l_wifi_modem_pin_find(name);
			if (pin == NULL || pin->bytes != segment->filesz) {
				GTA4L_WIFI_LOG("fw-seg idx=%u pin=0 "
				    "filesz=0x%x", segment->index,
				    segment->filesz);
				return 0;
			}
			GTA4L_WIFI_LOG("fw-seg start idx=%u off=0x%llx "
			    "file=0x%x mem=0x%x pin=%s", segment->index,
			    (unsigned long long)offset, segment->filesz,
			    segment->memsz, pin->name);
			status = gta4l_wifi_fat_read_pinned(&w2->fat,
			    path, destination, segment->filesz, pin,
			    &got);
			GTA4L_WIFI_LOG("fw-seg read idx=%u status=%d got=%u",
			    segment->index, status, got);
			if (status == GTA4L_WIFI_OK &&
			    loaded_count < GTA4L_WIFI_MDT_MAX_SEGMENTS) {
				loaded[loaded_count++] = pin;
			}
		}
		if (status == GTA4L_WIFI_OK &&
		    segment->memsz > segment->filesz) {
			memset(destination + segment->filesz, 0,
			    segment->memsz - segment->filesz);
		}
		GTA4L_WIFI_LOG("fw-seg idx=%u off=0x%llx file=0x%x "
		    "mem=0x%x status=%d", segment->index,
		    (unsigned long long)offset, segment->filesz,
		    segment->memsz, status);
		if (status != GTA4L_WIFI_OK) {
			return 0;
		}
	}
	for (i = 0u; i < gta4l_wifi_modem_pin_count; i++) {
		const struct gta4l_wifi_firmware_pin *pin =
		    &gta4l_wifi_modem_pins[i];
		char path[32];
		uint32_t got = 0u;
		uint32_t j;
		int used = 0;

		if (pin->name[0] != 'm' || pin->name[1] != 'o' ||
		    pin->name[6] != 'b') {
			continue;
		}
		for (j = 0u; j < loaded_count; j++) {
			if (loaded[j] == pin) {
				used = 1;
				break;
			}
		}
		if (used != 0) {
			continue;
		}
		memcpy(path, "image/", 6u);
		for (j = 0u; pin->name[j] != '\0' && j < 25u; j++) {
			path[6u + j] = pin->name[j];
		}
		path[6u + j] = '\0';
		status = gta4l_wifi_fat_read_pinned(&w2->fat, path,
		    NULL, 0u, pin, &got);
		GTA4L_WIFI_LOG("fw-extra name=%s bytes=%u status=%d",
		    pin->name, pin->bytes, status);
		if (status != GTA4L_WIFI_OK) {
			return 0;
		}
	}
	GTA4L_WIFI_LOG("fw load=1 segs=%u", loaded_count);
	return 1;
}

static int
wp_w2_poll_mpss(struct wp_w2_state *w2)
{
	uint32_t elapsed = 0u;
	uint32_t last_state = 0xffffffffu;
	int last_found = -1;
	int found_any = 0;

	while (elapsed <= WP_W2_MPSS_WAIT_MS) {
		struct gta4l_wifi_smem_item item;
		struct gta4l_wifi_smp2p_state state;
		int where = 0;
		int status;

		status = gta4l_wifi_smem_parse_layout(&w2->smem_reader,
		    &w2->smem_layout);
		if (status != GTA4L_WIFI_OK) {
			if (last_found != -2) {
				GTA4L_WIFI_LOG("mpss relayout=%d", status);
				last_found = -2;
			}
			IOSleep(WP_W2_MPSS_POLL_MS);
			elapsed += WP_W2_MPSS_POLL_MS;
			continue;
		}
		status = gta4l_wifi_smem_find_item(&w2->smem_reader,
		    &w2->smem_layout, GTA4L_WIFI_SMEM_HOST_MODEM,
		    GTA4L_WIFI_SMEM_HOST_APPS, GTA4L_WIFI_SMP2P_ITEM_IN,
		    &item);
		if (status != GTA4L_WIFI_OK &&
		    w2->smem_layout.has_global != 0u) {
			status = gta4l_wifi_smem_find_item(&w2->smem_reader,
			    &w2->smem_layout, GTA4L_WIFI_SMEM_HOST_GLOBAL,
			    GTA4L_WIFI_SMEM_HOST_GLOBAL,
			    GTA4L_WIFI_SMP2P_ITEM_IN, &item);
			where = 1;
		}
		if (status == GTA4L_WIFI_OK) {
			int parse = gta4l_wifi_smp2p_parse_inbound(
			    &w2->smem_reader, &item, &state);

			if (parse == GTA4L_WIFI_OK) {
				uint32_t value = state.state;

				if (value != last_state ||
				    last_found == 0) {
					GTA4L_WIFI_LOG("mpss-state t=%u "
					    "where=%s version=%u "
					    "features=0x%x flags=0x%x "
					    "valid=%u slave=%u state=0x%x "
					    "ready=%u handover=%u fatal=%u",
					    elapsed, where != 0 ? "global" :
					    "modem", state.version,
					    state.features, state.flags,
					    state.valid, state.has_slave,
					    value, (value >> 1) & 1u,
					    (value >> 2) & 1u,
					    value & 1u);
					last_state = value;
				}
				last_found = 1;
				if ((value & 1u) != 0u) {
					GTA4L_WIFI_LOG("mpss-fail fatal "
					    "state=0x%x", value);
					return 0;
				}
				if ((value & 0x2u) != 0u) {
					GTA4L_WIFI_LOG("mpss-ready "
					    "state=0x%x handover=%u", value,
					    (value >> 2) & 1u);
					return 1;
				}
			} else if (last_found != 1) {
				GTA4L_WIFI_LOG("mpss-state item=%u "
				    "parse=%d bytes=0x%x", item.offset,
				    parse, item.bytes);
				last_found = 1;
			}
			found_any = 1;
		} else if (last_found == -1 || last_found == 0) {
			GTA4L_WIFI_LOG("mpss-state t=%u item=absent "
			    "status=%d", elapsed, status);
			last_found = 0;
		}
		IOSleep(WP_W2_MPSS_POLL_MS);
		elapsed += WP_W2_MPSS_POLL_MS;
	}
	GTA4L_WIFI_LOG("mpss-timeout found=%d last=0x%x",
	    found_any, last_state);
	return 0;
}

static void
wp_w2_cleanup(struct wp_w2_state *w2)
{
	if (w2->fw.bounce != NULL) {
		IOFreeAligned(w2->fw.bounce,
		    WP_W2_BOUNCE_BYTES * WP_W2_FW_SLOTS);
		w2->fw.bounce = NULL;
	}
	if (w2->meta != NULL) {
		IOFreeContiguous(w2->meta, WP_W2_META_BYTES);
		w2->meta = NULL;
		w2->meta_pa = 0u;
	}
}


/* ---- W3 MPSS GLINK / QRTR / rmtfs / WLFW service ---------------------- */
#define WP_W3_GLINK_WAIT_MS 5000u
#define WP_W3_POLL_MS 1u
#define WP_W3_MAX_LOOP 120000u
#define WP_W3_WLFW_TIMEOUT_MS 10000u
#define WP_W3_SERVICE_TAIL_MS 3000u
/* The lower free run 0x46200000..0x4ab00000 is outside DarwinBoot's
 * 0x80000000 window and clear of the framebuffer; keep 4 KiB guards around
 * the assigned window as stock qcom,guard-memory does. */
#define WP_W3_RMTFS_BASE 0x4a800000u
#define WP_W3_RMTFS_SIZE 0x00200000u
#define WP_W3_RMTFS_GUARD 0x1000u
#define WP_W3_RMTFS_MAP_SIZE \
	(WP_W3_RMTFS_SIZE - 2u * WP_W3_RMTFS_GUARD)
#define WP_W3_RMTFS_WCOMB 0x6u
#define WP_W3_RMTFS_LOG_MAX 16u
#define WP_W3_QRTR_TRACE_MAX 256u
#define WP_W3_RMTFS_TRACE_MAX 24u
#define WP_W3_SUMMARY_MS 2000u
#define WP_W3_ANNOUNCE_MS 2000u
#define WP_W3_CRASH_REASON_ITEM 421u
#define WP_W3_OTHER_LOG_MAX 64u
#define WP_W3_QRTR_PORT_RMTFS 0x4000u
#define WP_W3_QRTR_PORT_WLFW 0x4001u
#define WP_W3_QRTR_PORT_PD 0x4002u
#define WP_W3_QRTR_PORT_TFTP 0x4003u
/* DATA QRTR frame 32+4+4060 fills a 4096-byte modem RX intent. */
#define WP_W3_TFTP_MAX_BLKSIZE 4060u
#define WP_W3_TFTP_MIN_BLKSIZE 8u
#define WP_W3_TFTP_PACKET_BYTES (4u + WP_W3_TFTP_MAX_BLKSIZE)
#define WP_W3_TFTP_OACK_BYTES 128u
#define WP_W3_TFTP_RW_BYTES 16384u
#define WP_W3_TFTP_RW_NAME 128u
#define WP_W3_QRTR_BUF_BYTES (GTA4L_WIFI_QRTR_HEADER_SIZE + 8192u)
#define WP_W3_WLFW_MSG_BYTES \
	(GTA4L_WIFI_QMI_HEADER_SIZE + 64u + GTA4L_WIFI_WLFW_MAX_DATA)
#define WP_W3_WLFW_RESP_BYTES 2048u
#define WP_W3_LOCAL_INTENTS 8u
#define WP_W3_LOCAL_RESERVED 2u
#define WP_W3_LOCAL_INTENT_BYTES 4096u
#define WP_W3_PENDING_SLOTS 4u
#define WP_W3_PENDING_BYTES WP_W3_QRTR_BUF_BYTES
#define WP_W3_EFS_FILES 4u
#define WP_W3_MCFG_FILES 8u
#define WP_W3_RMTFS_REPLY_BYTES 128u

enum wp_w3_wlfw_phase {
	WP_W3_PH_IDLE = 0,
	WP_W3_PH_IND_REG,
	WP_W3_PH_HOST_CAP,
	WP_W3_PH_MSA_INFO,
	WP_W3_PH_MSA_DELAY,
	WP_W3_PH_MSA_READY,
	WP_W3_PH_CAP,
	WP_W3_PH_WAIT_MSA_IND,
	WP_W3_PH_BDF,
	WP_W3_PH_CAL,
	WP_W3_PH_WAIT_FW_IND,
	WP_W3_PH_WLAN_CFG,
	WP_W3_PH_WLAN_MODE,
	WP_W3_PH_DONE,
	WP_W3_PH_FAILED
};

struct wp_w3_efs_spec {
	const char *partition;
	const char *path;
	uint32_t bytes;
};

static const struct wp_w3_efs_spec wp_w3_efs_specs[WP_W3_EFS_FILES] = {
	{ "modemst1", "/boot/modem_fs1", 4194304u },
	{ "modemst2", "/boot/modem_fs2", 4194304u },
	{ "fsc", "/boot/modem_fsc", 3407872u },
	{ "fsg", "/boot/modem_fsg", 14221312u }
};

struct wp_w3_mcfg_spec {
	const char *name;
	const char *fat_path;
};

static const struct wp_w3_mcfg_spec
    wp_w3_mcfg_specs[WP_W3_MCFG_FILES] = {
	{ "modem_pr/mcfg/configs/mcfg_hw/mbn_hw.txt",
	  "image/modem_pr/mcfg/configs/mcfg_hw/mbn_hw.txt" },
	{ "modem_pr/mcfg/configs/mcfg_sw/mbn_sw.dig",
	  "image/modem_pr/mcfg/configs/mcfg_sw/mbn_sw.dig" },
	{ "modem_pr/mcfg/configs/mcfg_sw/mbn_sw.txt",
	  "image/modem_pr/mcfg/configs/mcfg_sw/mbn_sw.txt" },
	{ "modem_pr/mcfg/configs/mcfg_sw/oem_ato.txt",
	  "image/modem_pr/mcfg/configs/mcfg_sw/oem_ato.txt" },
	{ "modem_pr/mcfg/configs/mcfg_sw/generic/korea/lgu/commerci/mcfg_sw.mbn",
	  "image/modem_pr/mcfg/configs/mcfg_sw/generic/korea/lgu/commerci/mcfg_sw.mbn" },
	{ "modem_pr/mcfg/configs/mcfg_sw/generic/korea/lgu/commerci/mcfg_sw.uns",
	  "image/modem_pr/mcfg/configs/mcfg_sw/generic/korea/lgu/commerci/mcfg_sw.uns" },
	{ "modem_pr/mcfg/configs/mcfg_sw/generic/korea/tta/commerci/mcfg_sw.mbn",
	  "image/modem_pr/mcfg/configs/mcfg_sw/generic/korea/tta/commerci/mcfg_sw.mbn" },
	{ "modem_pr/mcfg/configs/mcfg_sw/generic/korea/tta/commerci/mcfg_sw.uns",
	  "image/modem_pr/mcfg/configs/mcfg_sw/generic/korea/tta/commerci/mcfg_sw.uns" }
};

static const struct gta4l_wifi_ce_tgt_cfg wp_w3_wlan_tgt[] = {
	{ 0u, 2u, 32u, 2048u, 0u },
	{ 1u, 1u, 32u, 2048u, 0u },
	{ 2u, 1u, 64u, 2048u, 0u },
	{ 3u, 2u, 32u, 2048u, 0u },
	{ 4u, 2u, 256u, 256u, 8u },
	{ 5u, 2u, 1024u, 64u, 8u },
	{ 6u, 3u, 32u, 16384u, 0u },
	{ 7u, 4u, 0u, 0u, 8u },
	{ 8u, 1u, 32u, 2048u, 0u },
	{ 9u, 1u, 32u, 2048u, 0u },
	{ 10u, 1u, 32u, 2048u, 0u },
	{ 11u, 1u, 32u, 2048u, 0u }
};

static const struct gta4l_wifi_ce_svc_cfg wp_w3_wlan_svc[] = {
	{ 0x104u, 2u, 3u }, { 0x104u, 1u, 2u },
	{ 0x102u, 2u, 3u }, { 0x102u, 1u, 2u },
	{ 0x101u, 2u, 3u }, { 0x101u, 1u, 2u },
	{ 0x103u, 2u, 3u }, { 0x103u, 1u, 2u },
	{ 0x100u, 2u, 3u }, { 0x100u, 1u, 2u },
	{ 0x001u, 2u, 0u }, { 0x001u, 1u, 2u },
	{ 0xfe00u, 2u, 0u }, { 0xfe00u, 1u, 2u },
	{ 0x300u, 2u, 4u }, { 0x300u, 1u, 1u },
	{ 0xfe00u, 2u, 5u }, { 0x301u, 1u, 9u },
	{ 0x302u, 1u, 10u }, { 0x600u, 1u, 11u },
	{ 0u, 0u, 0u }
};

static const struct gta4l_wifi_shadow_reg wp_w3_wlan_shadow[] = {
	{ 0u, 0x3cu }, { 3u, 0x3cu }, { 4u, 0x3cu }, { 5u, 0x3cu },
	{ 7u, 0x3cu }, { 1u, 0x40u }, { 2u, 0x40u }, { 7u, 0x40u },
	{ 8u, 0x40u }, { 9u, 0x40u }, { 10u, 0x40u }, { 11u, 0x40u }
};

struct wp_w3_fat_bound {
	struct wp_w2_state *w2;
	uint64_t limit;
};

struct wp_w3_state {
	struct wp_w2_state *w2;
	struct gta4l_wifi_block_io apn_io;
	struct wp_w3_fat_bound apn_bound;
	struct gta4l_wifi_glink glink;
	struct gta4l_wifi_glink_io glink_io;
	uint8_t intent_buffers[WP_W3_LOCAL_INTENTS]
	    [WP_W3_LOCAL_INTENT_BYTES];
	uint8_t *intent_pointers[WP_W3_LOCAL_INTENTS];
	uint32_t intent_sizes[WP_W3_LOCAL_INTENTS];
	uint8_t pending_data[WP_W3_PENDING_SLOTS][WP_W3_PENDING_BYTES];
	uint32_t pending_length[WP_W3_PENDING_SLOTS];
	uint32_t pending_wait[WP_W3_PENDING_SLOTS];
	uint8_t pending_requested[WP_W3_PENDING_SLOTS];
	uint32_t pending_count;
	uint32_t pending_drops;
	uint8_t qrtr_tx_packet[WP_W3_QRTR_BUF_BYTES];
	uint8_t wlfw_msg[WP_W3_WLFW_MSG_BYTES];
	uint8_t wlfw_resp[WP_W3_WLFW_RESP_BYTES];
	uint32_t wlfw_resp_len;
	uint8_t wlfw_resp_ready;
	struct gta4l_wifi_rmtfs rmtfs;
	uint8_t rmtfs_reply[WP_W3_RMTFS_REPLY_BYTES];
	uint8_t *shared;
	uint64_t shared_pa;
	uint8_t *scm_page;
	uint64_t scm_pa;
	uint8_t *efs_data[WP_W3_EFS_FILES];
	uint32_t efs_bytes[WP_W3_EFS_FILES];
	uint8_t *bdf;
	uint32_t bdf_bytes;
	uint8_t bdf_ready;
	uint8_t *wlanmdsp;
	uint32_t wlanmdsp_bytes;
	uint8_t *modemuw;
	uint32_t modemuw_bytes;
	uint8_t *modemr;
	uint32_t modemr_bytes;
	uint8_t *mcfg_data[WP_W3_MCFG_FILES];
	uint32_t mcfg_bytes[WP_W3_MCFG_FILES];
	uint32_t tftp_missing;
	uint8_t tftp_tx[WP_W3_TFTP_PACKET_BYTES];
	uint8_t tftp_oack[WP_W3_TFTP_OACK_BYTES];
	uint8_t tftp_rw[WP_W3_TFTP_RW_BYTES];
	uint8_t tftp_rw_name[WP_W3_TFTP_RW_NAME];
	uint32_t tftp_oack_len;
	const uint8_t *tftp_data;
	const char *tftp_name;
	uint32_t tftp_node;
	uint32_t tftp_port;
	uint32_t tftp_base;
	uint32_t tftp_bytes;
	uint32_t tftp_blksize;
	uint32_t tftp_total_blocks;
	uint32_t tftp_requests;
	uint32_t tftp_done;
	uint32_t tftp_errors;
	uint32_t tftp_rw_len;
	uint32_t tftp_rw_name_len;
	uint32_t tftp_write_node;
	uint32_t tftp_write_port;
	uint32_t tftp_write_blksize;
	uint32_t tftp_wrq_rx;
	uint32_t tftp_wrq_requests;
	uint32_t tftp_wrq_done;
	uint32_t tftp_rrq_rx;
	uint16_t tftp_last_block;
	uint16_t tftp_pending_block;
	uint16_t tftp_write_next_block;
	uint8_t tftp_active;
	uint8_t tftp_await_oack;
	uint8_t tftp_pending;
	uint8_t tftp_rsize_set;
	uint8_t tftp_write_active;
	uint32_t servloc_requests;
	uint32_t servloc_responses;
	uint32_t servloc_logged;
	uint8_t glink_up_logged;
	uint8_t hello_logged;
	uint32_t modem_node;
	uint8_t hello_sent;
	uint32_t wlfw_node;
	uint32_t wlfw_port;
	uint8_t wlfw_known;
	uint32_t qrtr_rx;
	uint32_t qrtr_tx;
	uint32_t qrtr_servers;
	uint32_t qrtr_other;
	uint32_t qrtr_trace;
	uint32_t rmtfs_trace;
	uint32_t rmtfs_responses;
	uint32_t glink_errors;
	uint32_t loop_ms;
	uint32_t summary_ms;
	uint32_t announce_ms;
	uint8_t mpss_fatal;
	uint8_t crash_logged;
	uint32_t smp2p_checked_ms;
	uint32_t smp2p_last_state;
	uint8_t smp2p_seen;
	uint8_t wlfw_phase;
	uint16_t wlfw_txn;
	uint16_t wlfw_want_id;
	uint16_t wlfw_want_txn;
	uint64_t wlfw_wait_started;
	uint8_t wlfw_msa_ready_ind;
	uint8_t wlfw_fw_ready_ind;
	uint32_t wlfw_bdf_at;
	uint32_t wlfw_bdf_seg;
	uint8_t wlfw_bdf_last_end;
	uint8_t wlfw_failed;
	uint32_t wlfw_requests;
	uint32_t wlfw_responses;
	uint32_t wlfw_errors;
	struct gta4l_wifi_capability cap;
};

static struct wp_w3_state wp_w3;

static uint32_t
wp_glink_read32_cb(void *context, uint32_t offset)
{
	struct wp_w3_state *w3 = context;

	if (w3 == NULL || w3->w2 == NULL || w3->w2->smem == 0u ||
	    (offset & 3u) != 0u || offset > GTA4L_WIFI_SMEM_SIZE - 4u) {
		if (w3 != NULL) {
			w3->glink_errors++;
		}
		return 0u;
	}
	return wp_read32(w3->w2->smem, offset);
}

static void
wp_glink_write32_cb(void *context, uint32_t offset, uint32_t value)
{
	struct wp_w3_state *w3 = context;

	if (w3 == NULL || w3->w2 == NULL || w3->w2->smem == 0u ||
	    (offset & 3u) != 0u || offset > GTA4L_WIFI_SMEM_SIZE - 4u) {
		if (w3 != NULL) {
			w3->glink_errors++;
		}
		return;
	}
	wp_write32(w3->w2->smem, offset, value);
}

static void
wp_glink_barrier_cb(void *context)
{
	(void)context;
	wp_dsb();
}

static void
wp_glink_kick_cb(void *context)
{
	struct wp_w3_state *w3 = context;

	if (w3 != NULL && w3->w2 != NULL) {
		wp_apcs_kick(w3->w2, GTA4L_WIFI_MPSS_GLINK_CHANNEL);
	}
}

static int
wp_w3_remote_fits(struct wp_w3_state *w3, uint32_t length)
{
	unsigned int i;

	for (i = 0u; i < GTA4L_WIFI_GLINK_MAX_REMOTE_INTENTS; i++) {
		struct gta4l_wifi_glink_remote_intent *remote =
		    &w3->glink.remote[i];

		if (remote->valid != 0u && remote->busy == 0u &&
		    remote->size >= length) {
			return 1;
		}
	}
	return 0;
}

static void
wp_w3_pending_remove_head(struct wp_w3_state *w3)
{
	uint32_t i;

	w3->pending_count--;
	for (i = 0u; i < w3->pending_count; i++) {
		memcpy(w3->pending_data[i], w3->pending_data[i + 1u],
		    WP_W3_PENDING_BYTES);
		w3->pending_length[i] = w3->pending_length[i + 1u];
		w3->pending_wait[i] = w3->pending_wait[i + 1u];
		w3->pending_requested[i] = w3->pending_requested[i + 1u];
	}
}

static int
wp_w3_glink_send(struct wp_w3_state *w3, const uint8_t *data, size_t length)
{
	uint32_t slot;
	int status;

	if (data == NULL || length == 0u || length > WP_W3_PENDING_BYTES) {
		w3->pending_drops++;
		return -1;
	}
	if (w3->pending_count == 0u && w3->glink.channel_up != 0u &&
	    w3->glink.failed == 0u) {
		status = gta4l_wifi_glink_send(&w3->glink, data, length);
		if (status == GTA4L_WIFI_OK) {
			return 0;
		}
		if (status != GTA4L_WIFI_AGAIN) {
			GTA4L_WIFI_LOG("glink send failed status=%d len=%u",
			    status, (unsigned)length);
			w3->pending_drops++;
			return -1;
		}
	}
	if (w3->pending_count >= WP_W3_PENDING_SLOTS) {
		w3->pending_drops++;
		if (w3->pending_drops <= 4u ||
		    (w3->pending_drops % 8192u) == 0u) {
			GTA4L_WIFI_LOG("glink queue full len=%u drops=%u",
			    (unsigned)length, w3->pending_drops);
		}
		return -1;
	}
	slot = w3->pending_count++;
	memcpy(w3->pending_data[slot], data, length);
	w3->pending_length[slot] = (uint32_t)length;
	w3->pending_wait[slot] = 0u;
	w3->pending_requested[slot] = 0u;
	if (w3->glink.channel_up != 0u && w3->glink.failed == 0u &&
	    wp_w3_remote_fits(w3, (uint32_t)length) == 0) {
		status = gta4l_wifi_glink_request_intent(&w3->glink,
		    (uint32_t)length);
		if (status == GTA4L_WIFI_OK) {
			w3->pending_requested[slot] = 1u;
		}
	}
	return 0;
}

static void
wp_w3_retry_pending(struct wp_w3_state *w3)
{
	if (w3->glink.channel_up == 0u || w3->glink.failed != 0u) {
		return;
	}
	while (w3->pending_count > 0u) {
		int status;

		status = gta4l_wifi_glink_send(&w3->glink,
		    w3->pending_data[0], w3->pending_length[0]);
		if (status == GTA4L_WIFI_OK) {
			wp_w3_pending_remove_head(w3);
			continue;
		}
		if (status == GTA4L_WIFI_AGAIN) {
			if (wp_w3_remote_fits(w3,
			    w3->pending_length[0]) == 0) {
				if (w3->pending_requested[0] == 0u ||
				    w3->pending_wait[0] >= 250u) {
					if (gta4l_wifi_glink_request_intent(
					    &w3->glink,
					    w3->pending_length[0]) ==
					    GTA4L_WIFI_OK) {
						w3->pending_requested[0] =
						    1u;
						w3->pending_wait[0] = 0u;
					}
				}
				w3->pending_wait[0]++;
			}
			break;
		}
		GTA4L_WIFI_LOG("glink pending drop status=%d len=%u",
		    status, w3->pending_length[0]);
		wp_w3_pending_remove_head(w3);
		w3->pending_drops++;
	}
}

static int
wp_w3_qrtr_send(struct wp_w3_state *w3, uint32_t type, uint32_t src_port,
    uint32_t dst_node, uint32_t dst_port, const uint8_t *payload,
    size_t length)
{
	struct gta4l_wifi_qrtr_header header;
	size_t total;

	if (length > 8192u || (payload == NULL && length != 0u)) {
		return -1;
	}
	memset(&header, 0, sizeof(header));
	header.type = type;
	header.src_node = GTA4L_WIFI_QRTR_LOCAL_NODE;
	header.src_port = src_port;
	header.confirm_rx = 0u;
	header.size = (uint32_t)length;
	header.dst_node = dst_node;
	header.dst_port = dst_port;
	total = gta4l_wifi_qrtr_build(w3->qrtr_tx_packet,
	    sizeof(w3->qrtr_tx_packet), &header, payload, length);
	if (total == 0u) {
		GTA4L_WIFI_LOG("qrtr build failed type=%u len=%u", type,
		    (unsigned)length);
		return -1;
	}
	if (wp_w3_glink_send(w3, w3->qrtr_tx_packet, total) != 0) {
		return -1;
	}
	w3->qrtr_tx++;
	return 0;
}

static int
wp_w3_qrtr_ctrl_to(struct wp_w3_state *w3, uint32_t cmd, uint32_t a,
    uint32_t b, uint32_t c, uint32_t d, uint32_t dst_node,
    uint32_t dst_port)
{
	uint8_t payload[GTA4L_WIFI_QRTR_CTRL_SIZE];

	wp_put32le(payload + 0u, cmd);
	wp_put32le(payload + 4u, a);
	wp_put32le(payload + 8u, b);
	wp_put32le(payload + 12u, c);
	wp_put32le(payload + 16u, d);
	return wp_w3_qrtr_send(w3, cmd, GTA4L_WIFI_QRTR_PORT_CTRL,
	    dst_node, dst_port, payload, sizeof(payload));
}

static int
wp_w3_qrtr_ctrl(struct wp_w3_state *w3, uint32_t cmd, uint32_t a,
    uint32_t b, uint32_t c, uint32_t d, uint32_t dst_node)
{
	return wp_w3_qrtr_ctrl_to(w3, cmd, a, b, c, d, dst_node,
	    GTA4L_WIFI_QRTR_PORT_CTRL);
}

static int
wp_w3_announce_servers(struct wp_w3_state *w3, uint32_t node)
{
	int status = 0;

	if (wp_w3_qrtr_ctrl(w3, GTA4L_WIFI_QRTR_TYPE_NEW_SERVER,
	    GTA4L_WIFI_RMTFS_SERVICE, 1u,
	    GTA4L_WIFI_QRTR_LOCAL_NODE, WP_W3_QRTR_PORT_RMTFS, node) != 0) {
		w3->glink_errors++;
		status = -1;
	}
	if (wp_w3_qrtr_ctrl(w3, GTA4L_WIFI_QRTR_TYPE_NEW_SERVER,
	    GTA4L_WIFI_SERVLOC_SERVICE, GTA4L_WIFI_SERVLOC_VERSION,
	    GTA4L_WIFI_QRTR_LOCAL_NODE, WP_W3_QRTR_PORT_PD, node) != 0) {
		w3->glink_errors++;
		status = -1;
	}
	if (wp_w3_qrtr_ctrl(w3, GTA4L_WIFI_QRTR_TYPE_NEW_SERVER,
	    GTA4L_WIFI_TFTP_SERVICE, GTA4L_WIFI_TFTP_VERSION,
	    GTA4L_WIFI_QRTR_LOCAL_NODE, WP_W3_QRTR_PORT_TFTP, node) != 0) {
		w3->glink_errors++;
		status = -1;
	}
	return status;
}

static uint64_t
wp_w3_now_ms(void)
{
	uint64_t abstime = 0;
	uint64_t nanoseconds = 0;

	clock_get_uptime(&abstime);
	absolutetime_to_nanoseconds(abstime, &nanoseconds);
	return nanoseconds / 1000000u;
}

static void
wp_w3_log_crash_reason(struct wp_w2_state *w2)
{
	static const char *const where_names[2] = { "modem", "global" };
	const uint16_t hosts[2][2] = {
		{ GTA4L_WIFI_SMEM_HOST_MODEM, GTA4L_WIFI_SMEM_HOST_APPS },
		{ GTA4L_WIFI_SMEM_HOST_GLOBAL, GTA4L_WIFI_SMEM_HOST_GLOBAL }
	};
	struct gta4l_wifi_smem_item item;
	uint8_t raw[128];
	unsigned int i;

	if (w2 == NULL) {
		return;
	}
	if (gta4l_wifi_smem_parse_layout(&w2->smem_reader,
	    &w2->smem_layout) != GTA4L_WIFI_OK) {
		GTA4L_WIFI_LOG("w3-crash relayout failed");
		return;
	}
	for (i = 0u; i < 2u; i++) {
		char text[81];
		uint32_t bytes;
		uint32_t j;
		int status;

		status = gta4l_wifi_smem_find_item(&w2->smem_reader,
		    &w2->smem_layout, hosts[i][0], hosts[i][1],
		    WP_W3_CRASH_REASON_ITEM, &item);
		if (status != GTA4L_WIFI_OK) {
			GTA4L_WIFI_LOG("w3-crash where=%s status=%d",
			    where_names[i], status);
			continue;
		}
		bytes = item.bytes < sizeof(raw) ? item.bytes :
		    (uint32_t)sizeof(raw);
		memset(raw, 0, sizeof(raw));
		if (w2->smem_reader.read == NULL ||
		    w2->smem_reader.read(w2->smem_reader.context,
		    item.offset, raw, bytes) != 0) {
			GTA4L_WIFI_LOG("w3-crash where=%s read failed "
			    "off=0x%x bytes=%u", where_names[i],
			    item.offset, item.bytes);
			continue;
		}
		j = 0u;
		while (j < bytes && j < 80u && raw[j] != 0u) {
			uint8_t c = raw[j];

			text[j] = (c >= 32u && c <= 126u) ? (char)c : '.';
			j++;
		}
		text[j] = '\0';
		GTA4L_WIFI_LOG("w3-crash where=%s off=0x%x bytes=%u "
		    "text=%s first=0x%08x", where_names[i], item.offset,
		    item.bytes, j != 0u ? text : "-",
		    (unsigned)raw[0] | ((unsigned)raw[1] << 8) |
		    ((unsigned)raw[2] << 16) | ((unsigned)raw[3] << 24));
	}
}

static void
wp_w3_check_mpss(struct wp_w3_state *w3)
{
	struct wp_w2_state *w2 = w3->w2;
	struct gta4l_wifi_smem_item item;
	struct gta4l_wifi_smp2p_state state;
	uint32_t now = (uint32_t)wp_w3_now_ms();
	int where = 0;
	int status;
	int parse;
	uint32_t value;

	if (w2 == NULL || now - w3->smp2p_checked_ms < 100u) {
		return;
	}
	w3->smp2p_checked_ms = now;
	status = gta4l_wifi_smem_parse_layout(&w2->smem_reader,
	    &w2->smem_layout);
	if (status != GTA4L_WIFI_OK) {
		return;
	}
	status = gta4l_wifi_smem_find_item(&w2->smem_reader,
	    &w2->smem_layout, GTA4L_WIFI_SMEM_HOST_MODEM,
	    GTA4L_WIFI_SMEM_HOST_APPS, GTA4L_WIFI_SMP2P_ITEM_IN, &item);
	if (status != GTA4L_WIFI_OK &&
	    w2->smem_layout.has_global != 0u) {
		status = gta4l_wifi_smem_find_item(&w2->smem_reader,
		    &w2->smem_layout, GTA4L_WIFI_SMEM_HOST_GLOBAL,
		    GTA4L_WIFI_SMEM_HOST_GLOBAL,
		    GTA4L_WIFI_SMP2P_ITEM_IN, &item);
		where = 1;
	}
	if (status != GTA4L_WIFI_OK) {
		return;
	}
	parse = gta4l_wifi_smp2p_parse_inbound(&w2->smem_reader, &item,
	    &state);
	if (parse != GTA4L_WIFI_OK) {
		return;
	}
	value = state.state;
	if (w3->smp2p_seen != 0u && value == w3->smp2p_last_state) {
		return;
	}
	w3->smp2p_seen = 1u;
	w3->smp2p_last_state = value;
	if ((value & 1u) != 0u) {
		w3->mpss_fatal = 1u;
	}
	GTA4L_WIFI_LOG("w3-mpss where=%s state=0x%x ready=%u "
	    "handover=%u fatal=%u", where != 0 ? "global" : "modem",
	    value, (value >> 1) & 1u, (value >> 2) & 1u, value & 1u);
}

static void
wp_w3_wlfw_fail(struct wp_w3_state *w3, uint8_t phase, const char *reason)
{
	w3->wlfw_phase = WP_W3_PH_FAILED;
	w3->wlfw_failed = 1u;
	w3->wlfw_errors++;
	GTA4L_WIFI_LOG("wlfw-fail phase=%u reason=%s", phase, reason);
}

static int
wp_w3_wlfw_send(struct wp_w3_state *w3, uint16_t id, uint16_t txn,
    const uint8_t *message, size_t length, uint8_t next)
{
	int status;

	w3->wlfw_want_id = id;
	w3->wlfw_want_txn = txn;
	w3->wlfw_resp_ready = 0u;
	w3->wlfw_wait_started = wp_w3_now_ms();
	status = wp_w3_qrtr_send(w3, GTA4L_WIFI_QRTR_TYPE_DATA,
	    WP_W3_QRTR_PORT_WLFW, w3->wlfw_node, w3->wlfw_port, message,
	    length);
	if (status != 0) {
		wp_w3_wlfw_fail(w3, w3->wlfw_phase, "qrtr-send");
		return -1;
	}
	w3->wlfw_requests++;
	w3->wlfw_phase = next;
	return 0;
}

static void
wp_w3_wlfw_rx(struct wp_w3_state *w3, const uint8_t *data, size_t length)
{
	struct gta4l_wifi_qmi_message message;
	int status;

	status = gta4l_wifi_qmi_parse(data, length, &message);
	if (status != GTA4L_WIFI_OK) {
		GTA4L_WIFI_TRACE("wlfw rx parse=%d len=%u", status,
		    (unsigned)length);
		w3->wlfw_errors++;
		return;
	}
	if (message.type == GTA4L_WIFI_QMI_INDICATION) {
		if (message.message_id == GTA4L_WIFI_WLFW_MSA_READY_IND) {
			w3->wlfw_msa_ready_ind = 1u;
			GTA4L_WIFI_LOG("wlfw-ind msa-ready txn=%u len=%u",
			    message.transaction, (unsigned)length);
		} else if (message.message_id ==
		    GTA4L_WIFI_WLFW_FW_READY_IND) {
			w3->wlfw_fw_ready_ind = 1u;
			GTA4L_WIFI_LOG("wlfw-ind fw-ready txn=%u len=%u",
			    message.transaction, (unsigned)length);
		} else {
			GTA4L_WIFI_TRACE("wlfw-ind id=0x%x txn=%u len=%u",
			    message.message_id, message.transaction,
			    (unsigned)length);
		}
		return;
	}
	if (message.type == GTA4L_WIFI_QMI_RESPONSE) {
		if (message.message_id != w3->wlfw_want_id ||
		    message.transaction != w3->wlfw_want_txn) {
			GTA4L_WIFI_TRACE("wlfw-resp stale id=0x%x txn=%u "
			    "want=0x%x/%u len=%u", message.message_id,
			    message.transaction, w3->wlfw_want_id,
			    w3->wlfw_want_txn, (unsigned)length);
			return;
		}
		if (length > sizeof(w3->wlfw_resp)) {
			GTA4L_WIFI_TRACE("wlfw-resp too-long id=0x%x len=%u",
			    message.message_id, (unsigned)length);
			w3->wlfw_errors++;
			return;
		}
		memcpy(w3->wlfw_resp, data, length);
		w3->wlfw_resp_len = (uint32_t)length;
		w3->wlfw_resp_ready = 1u;
		w3->wlfw_responses++;
		return;
	}
	GTA4L_WIFI_TRACE("wlfw-rx type=%u id=0x%x txn=%u len=%u",
	    message.type, message.message_id, message.transaction,
	    (unsigned)length);
}

static uint16_t
wp_get16be(const uint8_t *data)
{
	return (uint16_t)(((uint16_t)data[0] << 8) | data[1]);
}

static void
wp_put16be(uint8_t *data, uint16_t value)
{
	data[0] = (uint8_t)(value >> 8);
	data[1] = (uint8_t)value;
}

static int
wp_w3_chars_equal(const uint8_t *data, size_t length, const char *text)
{
	size_t i;

	for (i = 0u; i < length; i++) {
		uint8_t a = data[i];
		uint8_t b = (uint8_t)text[i];

		if (b == 0u) {
			return 0;
		}
		if (a >= 'A' && a <= 'Z') {
			a = (uint8_t)(a + ('a' - 'A'));
		}
		if (b >= 'A' && b <= 'Z') {
			b = (uint8_t)(b + ('a' - 'A'));
		}
		if (a != b) {
			return 0;
		}
	}
	return text[length] == '\0';
}

/* ---- QRTR service locator (service 64, instance 0x101) --------------- */
struct wp_w3_pd_domain {
	const char *name;
	uint32_t instance;
	const char *const *services;
};

static const char *const wp_w3_audio_services[] = {
	"avs/audio", NULL
};

static const char *const wp_w3_root_services[] = {
	"gps/gps_service", NULL
};

static const char *const wp_w3_wlan_services[] = {
	"kernel/elf_loader", "wlan/fw", NULL
};

static const struct wp_w3_pd_domain wp_w3_pd_domains[] = {
	{ "msm/adsp/audio_pd", 74u, wp_w3_audio_services },
	{ "msm/adsp/root_pd", 74u, NULL },
	{ "msm/adsp/sensor_pd", 74u, NULL },
	{ "msm/cdsp/root_pd", 76u, NULL },
	{ "msm/modem/root_pd", 180u, wp_w3_root_services },
	{ "msm/modem/wlan_pd", 180u, wp_w3_wlan_services }
};

static int
wp_w3_domain_provides(const struct wp_w3_pd_domain *domain,
    const uint8_t *name, size_t length)
{
	size_t i;

	if (wp_w3_chars_equal(name, length, "tms/servreg")) {
		return 1;
	}
	if (domain->services == NULL) {
		return 0;
	}
	for (i = 0u; domain->services[i] != NULL; i++) {
		const char *service = domain->services[i];
		size_t j;

		for (j = 0u; j < length && service[j] != '\0'; j++) {
			if ((uint8_t)service[j] != name[j]) {
				break;
			}
		}
		if (j == length && service[j] == '\0') {
			return 1;
		}
	}
	return 0;
}

static void
wp_w3_servloc_rx(struct wp_w3_state *w3, uint32_t node, uint32_t port,
    const uint8_t *payload, size_t length)
{
	struct gta4l_wifi_qmi_message message;
	struct gta4l_wifi_qmi_builder builder;
	uint8_t answer[320];
	uint8_t result[4] = { 0u, 0u, 0u, 0u };
	uint8_t list[256];
	const uint8_t *name = NULL;
	const uint8_t *offset_data = NULL;
	uint16_t name_length = 0u;
	uint16_t offset_length = 0u;
	uint32_t first = 0u;
	uint32_t total = 0u;
	uint32_t listed = 0u;
	size_t pos = 1u;
	size_t answer_length;
	size_t i;
	int status;

	if (gta4l_wifi_qmi_parse(payload, length, &message) !=
	    GTA4L_WIFI_OK || message.type != GTA4L_WIFI_QMI_REQUEST) {
		return;
	}
	w3->servloc_requests++;
	gta4l_wifi_qmi_begin(&builder, answer, sizeof(answer),
	    GTA4L_WIFI_QMI_RESPONSE, message.transaction,
	    message.message_id);
	gta4l_wifi_qmi_add_tlv(&builder, 0x02u, result, sizeof(result));
	if (message.message_id == GTA4L_WIFI_SERVLOC_PFR) {
		answer_length = gta4l_wifi_qmi_finish(&builder);
		if (answer_length != 0u &&
		    wp_w3_qrtr_send(w3, GTA4L_WIFI_QRTR_TYPE_DATA,
		    WP_W3_QRTR_PORT_PD, node, port, answer,
		    answer_length) == 0) {
			w3->servloc_responses++;
		}
		if (w3->servloc_logged < 16u) {
			w3->servloc_logged++;
			GTA4L_WIFI_LOG("servloc pfr txn=%u",
			    message.transaction);
		}
		return;
	}
	if (message.message_id != GTA4L_WIFI_SERVLOC_GET_DOMAIN_LIST) {
		if (w3->servloc_logged < 32u) {
			w3->servloc_logged++;
			GTA4L_WIFI_LOG("servloc unhandled txn=%u id=0x%x "
			    "len=%u node=%u port=0x%x",
			    message.transaction, message.message_id,
			    (unsigned)length, node, port);
		}
		return;
	}
	if (gta4l_wifi_qmi_tlv(&message, 0x01u, &name,
	    &name_length) != GTA4L_WIFI_OK || name == NULL ||
	    name_length > 64u) {
		GTA4L_WIFI_LOG("servloc malformed txn=%u name_len=%u "
		    "len=%u", message.transaction, name_length,
		    (unsigned)length);
		return;
	}
	while (name_length != 0u && name[name_length - 1u] == 0u) {
		name_length--;
	}
	if (gta4l_wifi_qmi_tlv(&message, 0x10u, &offset_data,
	    &offset_length) == GTA4L_WIFI_OK) {
		if (offset_length != 4u) {
			return;
		}
		first = (uint32_t)offset_data[0] |
		    ((uint32_t)offset_data[1] << 8) |
		    ((uint32_t)offset_data[2] << 16) |
		    ((uint32_t)offset_data[3] << 24);
	}
	list[0] = 0u;
	for (i = 0u; i < sizeof(wp_w3_pd_domains) /
	    sizeof(wp_w3_pd_domains[0]); i++) {
		const struct wp_w3_pd_domain *domain =
		    &wp_w3_pd_domains[i];
		size_t name_bytes = strlen(domain->name);

		if (!wp_w3_domain_provides(domain, name, name_length)) {
			continue;
		}
		if (total++ < first) {
			continue;
		}
		if (name_bytes > 255u ||
		    pos + 1u + name_bytes + 9u > sizeof(list)) {
			break;
		}
		list[pos++] = (uint8_t)name_bytes;
		memcpy(list + pos, domain->name, name_bytes);
		pos += name_bytes;
		wp_put32le(list + pos, domain->instance);
		pos += 4u;
		list[pos++] = 0u;
		wp_put32le(list + pos, 0u);
		pos += 4u;
		listed++;
	}
	list[0] = (uint8_t)listed;
	gta4l_wifi_qmi_add_u16(&builder, 0x10u, (uint16_t)total);
	gta4l_wifi_qmi_add_u16(&builder, 0x11u, 1u);
	if (total != 0u) {
		gta4l_wifi_qmi_add_tlv(&builder, 0x12u, list,
		    (uint16_t)pos);
	}
	answer_length = gta4l_wifi_qmi_finish(&builder);
	if (answer_length == 0u) {
		return;
	}
	status = wp_w3_qrtr_send(w3, GTA4L_WIFI_QRTR_TYPE_DATA,
	    WP_W3_QRTR_PORT_PD, node, port, answer, answer_length);
	if (status == 0) {
		w3->servloc_responses++;
	}
	if (w3->servloc_logged < 32u) {
		char service[17];
		size_t copy = name_length < 16u ? name_length : 16u;

		memcpy(service, name, copy);
		service[copy] = '\0';
		w3->servloc_logged++;
		GTA4L_WIFI_LOG("servloc svc=%s off=%u total=%u listed=%u "
		    "len=%u", service, first, total, listed,
		    (unsigned)answer_length);
	}
}

/* ---- QRTR TFTP server (service 4096, version 1) ---------------------- */
struct wp_w3_tftp_opts {
	uint32_t blksize;
	uint32_t timeout_value;
	uint32_t tsize;
	uint32_t rsize;
	uint32_t seek;
	uint8_t have_blksize;
	uint8_t have_timeoutms;
	uint8_t have_timeout;
	uint8_t have_tsize;
	uint8_t have_rsize;
	uint8_t have_seek;
	uint8_t have_wsize;
	uint8_t have_unlink;
	uint8_t have_any;
};

static int
wp_w3_tftp_next_string(const uint8_t *payload, size_t length, size_t *at,
    const uint8_t **string, size_t *string_length)
{
	size_t start = *at;

	while (*at < length && payload[*at] != 0u) {
		(*at)++;
	}
	if (*at >= length) {
		return -1;
	}
	*string = payload + start;
	*string_length = *at - start;
	(*at)++;
	return 0;
}

static int
wp_w3_tftp_parse_number(const uint8_t *data, size_t length,
    uint32_t *value)
{
	uint32_t parsed = 0u;
	size_t i;

	if (length == 0u) {
		return -1;
	}
	for (i = 0u; i < length; i++) {
		uint32_t digit;

		if (data[i] < '0' || data[i] > '9') {
			return -1;
		}
		digit = (uint32_t)(data[i] - '0');
		if (parsed > (0xffffffffu - digit) / 10u) {
			return -1;
		}
		parsed = parsed * 10u + digit;
	}
	*value = parsed;
	return 0;
}

static int
wp_w3_tftp_oack_add(uint8_t *buffer, size_t capacity, size_t *at,
    const char *name, uint32_t value)
{
	uint8_t digits[10];
	size_t name_length = strlen(name);
	unsigned int count = 0u;

	if (*at + name_length + 1u + 11u > capacity) {
		return -1;
	}
	memcpy(buffer + *at, name, name_length);
	*at += name_length;
	buffer[(*at)++] = 0u;
	do {
		digits[count++] = (uint8_t)('0' + (value % 10u));
		value /= 10u;
	} while (value != 0u);
	while (count != 0u) {
		buffer[(*at)++] = digits[--count];
	}
	buffer[(*at)++] = 0u;
	return 0;
}

static const uint8_t *
wp_w3_tftp_strip_readonly_prefix(const uint8_t *filename, size_t *length)
{
	static const char *const prefixes[] = {
		"/readonly/firmware/image/",
		"/readonly/firmware/",
		"/readonly/vendor/firmware_mnt/image/",
		"/readonly/vendor/firmware/"
	};
	unsigned int p;

	for (p = 0u; p < sizeof(prefixes) / sizeof(prefixes[0]); p++) {
		size_t prefix_length = strlen(prefixes[p]);
		size_t i;

		if (*length < prefix_length) {
			continue;
		}
		for (i = 0u; i < prefix_length; i++) {
			uint8_t a = filename[i];
			uint8_t b = (uint8_t)prefixes[p][i];

			if (a >= 'A' && a <= 'Z') {
				a = (uint8_t)(a + ('a' - 'A'));
			}
			if (b >= 'A' && b <= 'Z') {
				b = (uint8_t)(b + ('a' - 'A'));
			}
			if (a != b) {
				break;
			}
		}
		if (i == prefix_length) {
			*length -= prefix_length;
			return filename + prefix_length;
		}
	}
	return NULL;
}

static int
wp_w3_tftp_find(struct wp_w3_state *w3, const uint8_t *filename,
    size_t length, const uint8_t **data, uint32_t *bytes,
    const char **name)
{
	const uint8_t *base = filename;
	size_t base_length;
	size_t i;

	for (i = 0u; i < length; i++) {
		if (filename[i] == '/') {
			base = filename + i + 1u;
		}
	}
	base_length = (size_t)((filename + length) - base);
	if (wp_w3_chars_equal(base, base_length, "wlanmdsp.mbn") &&
	    w3->wlanmdsp != NULL) {
		*data = w3->wlanmdsp;
		*bytes = w3->wlanmdsp_bytes;
		*name = "wlanmdsp.mbn";
		return 1;
	}
	if (wp_w3_chars_equal(base, base_length, "modemuw.jsn") &&
	    w3->modemuw != NULL) {
		*data = w3->modemuw;
		*bytes = w3->modemuw_bytes;
		*name = "modemuw.jsn";
		return 1;
	}
	if (wp_w3_chars_equal(base, base_length, "modemr.jsn") &&
	    w3->modemr != NULL) {
		*data = w3->modemr;
		*bytes = w3->modemr_bytes;
		*name = "modemr.jsn";
		return 1;
	}
	if (wp_w3_chars_equal(base, base_length, "bdwlan.bin") &&
	    w3->bdf != NULL) {
		*data = w3->bdf;
		*bytes = w3->bdf_bytes;
		*name = "bdwlan.bin";
		return 1;
	}
	if (w3->tftp_rw_name_len == length &&
	    length <= sizeof(w3->tftp_rw_name) &&
	    memcmp(filename, w3->tftp_rw_name, length) == 0) {
		*data = w3->tftp_rw;
		*bytes = w3->tftp_rw_len;
		*name = "readwrite";
		return 1;
	}
	{
		size_t relative_length = length;
		const uint8_t *relative =
		    wp_w3_tftp_strip_readonly_prefix(filename,
		    &relative_length);

		if (relative != NULL) {
			for (i = 0u; i < WP_W3_MCFG_FILES; i++) {
				if (wp_w3_chars_equal(relative,
				    relative_length,
				    wp_w3_mcfg_specs[i].name) &&
				    w3->mcfg_data[i] != NULL) {
					*data = w3->mcfg_data[i];
					*bytes = w3->mcfg_bytes[i];
					*name = wp_w3_mcfg_specs[i].name;
					return 1;
				}
			}
		}
	}
	return 0;
}

static void
wp_w3_tftp_send_error(struct wp_w3_state *w3, uint32_t node,
    uint32_t port, uint16_t code, const char *message)
{
	size_t message_length = strlen(message);
	size_t total;

	if (message_length > sizeof(w3->tftp_tx) - 5u) {
		message_length = sizeof(w3->tftp_tx) - 5u;
	}
	w3->tftp_tx[0] = 0u;
	w3->tftp_tx[1] = 5u;
	wp_put16be(w3->tftp_tx + 2u, code);
	memcpy(w3->tftp_tx + 4u, message, message_length);
	w3->tftp_tx[4u + message_length] = 0u;
	total = 5u + message_length;
	if (wp_w3_qrtr_send(w3, GTA4L_WIFI_QRTR_TYPE_DATA,
	    WP_W3_QRTR_PORT_TFTP, node, port, w3->tftp_tx,
	    total) != 0) {
		w3->tftp_errors++;
	}
}

static int
wp_w3_tftp_send_ack(struct wp_w3_state *w3, uint32_t node, uint32_t port,
    uint16_t block)
{
	uint8_t ack[4];

	ack[0] = 0u;
	ack[1] = 4u;
	wp_put16be(ack + 2u, block);
	if (wp_w3_qrtr_send(w3, GTA4L_WIFI_QRTR_TYPE_DATA,
	    WP_W3_QRTR_PORT_TFTP, node, port, ack, sizeof(ack)) != 0) {
		w3->tftp_errors++;
		return -1;
	}
	return 0;
}

static void
wp_w3_tftp_log_packet(const char *kind, uint32_t node, uint32_t port,
    const uint8_t *payload, size_t length)
{
	static const char digits[] = "0123456789abcdef";
	char hex[65];
	char text[81];
	size_t hex_bytes = length > 32u ? 32u : length;
	size_t i;
	unsigned int text_at = 0u;
	unsigned int segment = 0u;

	for (i = 0u; i < hex_bytes; i++) {
		hex[i * 2u] = digits[payload[i] >> 4];
		hex[i * 2u + 1u] = digits[payload[i] & 0x0fu];
	}
	hex[hex_bytes * 2u] = '\0';
	for (i = 2u; i < length && text_at + 2u < sizeof(text); i++) {
		uint8_t c = payload[i];

		if (c == 0u) {
			if (segment != 0u) {
				text[text_at++] = '|';
				segment = 0u;
			}
		} else if (c >= 0x20u && c < 0x7fu) {
			text[text_at++] = (char)c;
			segment = 1u;
		}
	}
	text[text_at] = '\0';
	GTA4L_WIFI_LOG("w3-tftp %s len=%u node=%u port=0x%x hex=%s txt=%s",
	    kind, (unsigned)length, node, port, hex, text);
}

static int
wp_w3_tftp_parse_options(struct wp_w3_state *w3,
    const uint8_t *payload, size_t length, size_t at,
    struct wp_w3_tftp_opts *opts, uint32_t node, uint32_t port)
{
	memset(opts, 0, sizeof(*opts));
	opts->blksize = 512u;
	opts->timeout_value = 1000u;
	while (at < length) {
		const uint8_t *option = NULL;
		const uint8_t *value = NULL;
		size_t option_length = 0u;
		size_t value_length = 0u;
		uint32_t parsed = 0u;
		int recognized = 0;

		if (payload[at] == 0u) {
			at++;
			continue;
		}
		if (wp_w3_tftp_next_string(payload, length, &at, &option,
		    &option_length) != 0 ||
		    wp_w3_tftp_next_string(payload, length, &at, &value,
		    &value_length) != 0) {
			wp_w3_tftp_send_error(w3, node, port, 8u,
			    "Option negotiation failed");
			return -1;
		}
		opts->have_any = 1u;
		if (wp_w3_chars_equal(option, option_length,
		    "blksize") ||
		    wp_w3_chars_equal(option, option_length,
		    "timeoutms") ||
		    wp_w3_chars_equal(option, option_length,
		    "timeout") ||
		    wp_w3_chars_equal(option, option_length,
		    "tsize") ||
		    wp_w3_chars_equal(option, option_length,
		    "rsize") ||
		    wp_w3_chars_equal(option, option_length,
		    "seek") ||
		    wp_w3_chars_equal(option, option_length,
		    "wsize") ||
		    wp_w3_chars_equal(option, option_length,
		    "unlink")) {
			recognized = 1;
		}
		if (recognized != 0 &&
		    wp_w3_tftp_parse_number(value, value_length,
		    &parsed) != 0) {
			wp_w3_tftp_send_error(w3, node, port, 8u,
			    "Option negotiation failed");
			return -1;
		}
		if (wp_w3_chars_equal(option, option_length,
		    "blksize")) {
			if (parsed < WP_W3_TFTP_MIN_BLKSIZE ||
			    parsed > 65464u) {
				wp_w3_tftp_send_error(w3, node, port, 8u,
				    "Option negotiation failed");
				return -1;
			}
			opts->blksize = parsed > WP_W3_TFTP_MAX_BLKSIZE ?
			    WP_W3_TFTP_MAX_BLKSIZE : parsed;
			opts->have_blksize = 1u;
		} else if (wp_w3_chars_equal(option, option_length,
		    "timeoutms")) {
			if (parsed < 1u || parsed > 255000u) {
				wp_w3_tftp_send_error(w3, node, port, 8u,
				    "Option negotiation failed");
				return -1;
			}
			opts->timeout_value = parsed;
			opts->have_timeoutms = 1u;
		} else if (wp_w3_chars_equal(option, option_length,
		    "timeout")) {
			if (parsed < 1u || parsed > 255u) {
				wp_w3_tftp_send_error(w3, node, port, 8u,
				    "Option negotiation failed");
				return -1;
			}
			opts->timeout_value = parsed;
			opts->have_timeout = 1u;
		} else if (wp_w3_chars_equal(option, option_length,
		    "tsize")) {
			opts->tsize = parsed;
			opts->have_tsize = 1u;
		} else if (wp_w3_chars_equal(option, option_length,
		    "rsize")) {
			if (parsed < 1u) {
				wp_w3_tftp_send_error(w3, node, port, 8u,
				    "Option negotiation failed");
				return -1;
			}
			opts->rsize = parsed;
			opts->have_rsize = 1u;
		} else if (wp_w3_chars_equal(option, option_length,
		    "seek")) {
			opts->seek = parsed;
			opts->have_seek = 1u;
		} else if (wp_w3_chars_equal(option, option_length,
		    "wsize")) {
			if (parsed < 1u || parsed > 65535u) {
				wp_w3_tftp_send_error(w3, node, port, 8u,
				    "Option negotiation failed");
				return -1;
			}
			opts->have_wsize = 1u;
		} else if (wp_w3_chars_equal(option, option_length,
		    "unlink")) {
			opts->have_unlink = 1u;
		}
	}
	return 0;
}

static int
wp_w3_tftp_send_oack(struct wp_w3_state *w3)
{
	int status;

	status = wp_w3_qrtr_send(w3, GTA4L_WIFI_QRTR_TYPE_DATA,
	    WP_W3_QRTR_PORT_TFTP, w3->tftp_node, w3->tftp_port,
	    w3->tftp_oack, w3->tftp_oack_len);
	if (status != 0) {
		w3->tftp_pending = 1u;
		return -1;
	}
	w3->tftp_pending = 0u;
	w3->tftp_await_oack = 1u;
	return 0;
}

static int
wp_w3_tftp_send_block(struct wp_w3_state *w3, uint16_t block)
{
	uint64_t offset = (uint64_t)(uint32_t)(block - 1u) *
	    w3->tftp_blksize;
	uint32_t data_length = 0u;

	if (offset < w3->tftp_bytes) {
		uint64_t remaining = w3->tftp_bytes - offset;

		data_length = remaining > w3->tftp_blksize ?
		    w3->tftp_blksize : (uint32_t)remaining;
		memcpy(w3->tftp_tx + 4u,
		    w3->tftp_data + w3->tftp_base + (uint32_t)offset,
		    data_length);
	} else if (offset > w3->tftp_bytes) {
		return -1;
	}
	w3->tftp_tx[0] = 0u;
	w3->tftp_tx[1] = 3u;
	wp_put16be(w3->tftp_tx + 2u, block);
	if (wp_w3_qrtr_send(w3, GTA4L_WIFI_QRTR_TYPE_DATA,
	    WP_W3_QRTR_PORT_TFTP, w3->tftp_node, w3->tftp_port,
	    w3->tftp_tx, 4u + data_length) != 0) {
		w3->tftp_pending = 2u;
		w3->tftp_pending_block = block;
		return -1;
	}
	w3->tftp_pending = 0u;
	w3->tftp_last_block = block;
	return 0;
}

static void
wp_w3_tftp_poll(struct wp_w3_state *w3)
{
	if (w3->tftp_active == 0u || w3->tftp_pending == 0u) {
		return;
	}
	if (w3->tftp_pending == 1u) {
		(void)wp_w3_tftp_send_oack(w3);
	} else if (w3->tftp_pending == 2u) {
		(void)wp_w3_tftp_send_block(w3, w3->tftp_pending_block);
	}
}

static void
wp_w3_tftp_log_missing(struct wp_w3_state *w3, const uint8_t *filename,
    size_t length)
{
	char path[97];
	size_t i;

	if (w3->tftp_missing >= 8u) {
		return;
	}
	w3->tftp_missing++;
	for (i = 0u; i < length && i + 1u < sizeof(path); i++) {
		uint8_t c = filename[i];

		path[i] = (c >= 0x20u && c < 0x7fu) ? (char)c : '?';
	}
	path[i] = '\0';
	GTA4L_WIFI_LOG("w3-tftp miss path=%s len=%u", path,
	    (unsigned)length);
}

static void
wp_w3_tftp_rrq(struct wp_w3_state *w3, uint32_t node, uint32_t port,
    const uint8_t *payload, size_t length)
{
	struct wp_w3_tftp_opts opts;
	const uint8_t *filename = NULL;
	const uint8_t *mode = NULL;
	const uint8_t *data = NULL;
	const char *name = NULL;
	size_t filename_length = 0u;
	size_t mode_length = 0u;
	size_t at = 2u;
	uint32_t file_bytes = 0u;
	uint32_t base;
	uint32_t available;
	uint32_t transfer_bytes;
	uint32_t total_blocks;
	uint8_t rsize_set = 0u;
	size_t oack_at = 2u;
	int status;

	if (wp_w3_tftp_next_string(payload, length, &at, &filename,
	    &filename_length) != 0 ||
	    wp_w3_tftp_next_string(payload, length, &at, &mode,
	    &mode_length) != 0) {
		wp_w3_tftp_send_error(w3, node, port, 4u,
		    "Malformed request");
		return;
	}
	if (!wp_w3_chars_equal(mode, mode_length, "octet")) {
		wp_w3_tftp_send_error(w3, node, port, 4u,
		    "Only octet mode supported");
		return;
	}
	if (wp_w3_tftp_parse_options(w3, payload, length, at, &opts,
	    node, port) != 0) {
		return;
	}
	if (!wp_w3_tftp_find(w3, filename, filename_length, &data,
	    &file_bytes, &name)) {
		wp_w3_tftp_log_missing(w3, filename, filename_length);
		wp_w3_tftp_send_error(w3, node, port, 1u, "File not found");
		return;
	}
	base = opts.have_seek != 0u ? opts.seek : 0u;
	if (base > file_bytes) {
		wp_w3_tftp_send_error(w3, node, port, 0u,
		    "Seek out of range");
		return;
	}
	available = file_bytes - base;
	if (opts.have_rsize != 0u) {
		if (opts.rsize > available) {
			opts.rsize = available;
		}
		transfer_bytes = opts.rsize;
		rsize_set = 1u;
	} else {
		transfer_bytes = available;
	}
	if (transfer_bytes == 0u) {
		total_blocks = 1u;
	} else {
		total_blocks = (transfer_bytes + opts.blksize - 1u) /
		    opts.blksize;
		if (rsize_set == 0u &&
		    (transfer_bytes % opts.blksize) == 0u) {
			total_blocks++;
		}
	}
	if (total_blocks > 65535u) {
		wp_w3_tftp_send_error(w3, node, port, 0u,
		    "Transfer too large");
		return;
	}
	w3->tftp_active = 1u;
	w3->tftp_write_active = 0u;
	w3->tftp_await_oack = 0u;
	w3->tftp_pending = 0u;
	w3->tftp_node = node;
	w3->tftp_port = port;
	w3->tftp_data = data;
	w3->tftp_name = name;
	w3->tftp_base = base;
	w3->tftp_bytes = transfer_bytes;
	w3->tftp_blksize = opts.blksize;
	w3->tftp_total_blocks = total_blocks;
	w3->tftp_last_block = 0u;
	w3->tftp_pending_block = 0u;
	w3->tftp_rsize_set = rsize_set;
	w3->tftp_requests++;
	if (w3->tftp_requests <= 16u) {
		GTA4L_WIFI_LOG("w3-tftp rrq file=%s bytes=%u blk=%u "
		    "seek=%u rsize=%u opts=%u", name, transfer_bytes,
		    opts.blksize, base,
		    opts.have_rsize != 0u ? opts.rsize : 0u,
		    opts.have_any);
	}
	if (opts.have_any != 0u) {
		w3->tftp_oack[0] = 0u;
		w3->tftp_oack[1] = 6u;
		if (wp_w3_tftp_oack_add(w3->tftp_oack,
		    sizeof(w3->tftp_oack), &oack_at, "blksize",
		    opts.blksize) != 0 ||
		    wp_w3_tftp_oack_add(w3->tftp_oack,
		    sizeof(w3->tftp_oack), &oack_at,
		    opts.have_timeout != 0u ? "timeout" : "timeoutms",
		    opts.timeout_value) != 0 ||
		    (opts.have_tsize != 0u &&
		    wp_w3_tftp_oack_add(w3->tftp_oack,
		    sizeof(w3->tftp_oack), &oack_at, "tsize",
		    file_bytes) != 0) ||
		    (opts.have_rsize != 0u &&
		    wp_w3_tftp_oack_add(w3->tftp_oack,
		    sizeof(w3->tftp_oack), &oack_at, "rsize",
		    opts.rsize) != 0) ||
		    (opts.have_seek != 0u &&
		    wp_w3_tftp_oack_add(w3->tftp_oack,
		    sizeof(w3->tftp_oack), &oack_at, "seek", base) !=
		    0) ||
		    (opts.have_wsize != 0u &&
		    wp_w3_tftp_oack_add(w3->tftp_oack,
		    sizeof(w3->tftp_oack), &oack_at, "wsize", 1u) !=
		    0)) {
			w3->tftp_active = 0u;
			wp_w3_tftp_send_error(w3, node, port, 8u,
			    "Option negotiation failed");
			return;
		}
		w3->tftp_oack_len = (uint32_t)oack_at;
		status = wp_w3_tftp_send_oack(w3);
		if (status != 0) {
			GTA4L_WIFI_LOG("w3-tftp oack queued");
		}
	} else {
		status = wp_w3_tftp_send_block(w3, 1u);
		if (status != 0) {
			GTA4L_WIFI_LOG("w3-tftp data queued");
		}
	}
}

static void
wp_w3_tftp_ack(struct wp_w3_state *w3, uint32_t node, uint32_t port,
    uint16_t block)
{
	if (w3->tftp_active == 0u || node != w3->tftp_node ||
	    port != w3->tftp_port) {
		return;
	}
	if (w3->tftp_await_oack != 0u) {
		if (block == 0u) {
			w3->tftp_await_oack = 0u;
			(void)wp_w3_tftp_send_block(w3, 1u);
		}
		return;
	}
	if (w3->tftp_last_block == 0u) {
		return;
	}
	if (block == w3->tftp_last_block) {
		if (w3->tftp_last_block >= w3->tftp_total_blocks) {
			w3->tftp_active = 0u;
			w3->tftp_done++;
			if (w3->tftp_done <= 16u) {
				GTA4L_WIFI_LOG("w3-tftp done file=%s "
				    "blocks=%u bytes=%u", w3->tftp_name,
				    w3->tftp_total_blocks, w3->tftp_bytes);
			}
		} else {
			(void)wp_w3_tftp_send_block(w3,
			    (uint16_t)(w3->tftp_last_block + 1u));
		}
	} else if (block == (uint16_t)(w3->tftp_last_block - 1u) ||
	    (w3->tftp_last_block == 1u && block == 0u)) {
		if (w3->tftp_pending == 0u) {
			(void)wp_w3_tftp_send_block(w3,
			    w3->tftp_last_block);
		}
	}
}

static int
wp_w3_tftp_path_is_readwrite(const uint8_t *filename, size_t length)
{
	static const char prefix[] = "/readwrite/";
	size_t i;

	if (length <= sizeof(prefix) - 1u ||
	    length >= WP_W3_TFTP_RW_NAME ||
	    memcmp(filename, prefix, sizeof(prefix) - 1u) != 0) {
		return 0;
	}
	for (i = 0u; i < length; i++) {
		if (filename[i] < 0x20u || filename[i] >= 0x7fu ||
		    filename[i] == '\\') {
			return 0;
		}
		if (filename[i] == '.' && i + 1u < length &&
		    filename[i + 1u] == '.') {
			return 0;
		}
	}
	return 1;
}

static int
wp_w3_tftp_wrq_oack(struct wp_w3_state *w3, uint32_t node, uint32_t port,
    const struct wp_w3_tftp_opts *opts)
{
	size_t oack_at = 2u;
	int status;

	w3->tftp_oack[0] = 0u;
	w3->tftp_oack[1] = 6u;
	if (wp_w3_tftp_oack_add(w3->tftp_oack, sizeof(w3->tftp_oack),
	    &oack_at, "blksize", opts->blksize) != 0 ||
	    wp_w3_tftp_oack_add(w3->tftp_oack, sizeof(w3->tftp_oack),
	    &oack_at, opts->have_timeout != 0u ? "timeout" : "timeoutms",
	    opts->timeout_value) != 0 ||
	    (opts->have_tsize != 0u &&
	    wp_w3_tftp_oack_add(w3->tftp_oack, sizeof(w3->tftp_oack),
	    &oack_at, "tsize", opts->tsize) != 0) ||
	    (opts->have_rsize != 0u &&
	    wp_w3_tftp_oack_add(w3->tftp_oack, sizeof(w3->tftp_oack),
	    &oack_at, "rsize", opts->rsize) != 0) ||
	    (opts->have_wsize != 0u &&
	    wp_w3_tftp_oack_add(w3->tftp_oack, sizeof(w3->tftp_oack),
	    &oack_at, "wsize", 1u) != 0)) {
		wp_w3_tftp_send_error(w3, node, port, 8u,
		    "Option negotiation failed");
		return -1;
	}
	w3->tftp_oack_len = (uint32_t)oack_at;
	status = wp_w3_qrtr_send(w3, GTA4L_WIFI_QRTR_TYPE_DATA,
	    WP_W3_QRTR_PORT_TFTP, node, port, w3->tftp_oack,
	    w3->tftp_oack_len);
	if (status != 0) {
		w3->tftp_errors++;
		GTA4L_WIFI_LOG("w3-tftp wrq oack fail");
		return -1;
	}
	return 0;
}

static void
wp_w3_tftp_wrq(struct wp_w3_state *w3, uint32_t node, uint32_t port,
    const uint8_t *payload, size_t length)
{
	struct wp_w3_tftp_opts opts;
	const uint8_t *filename = NULL;
	const uint8_t *mode = NULL;
	size_t filename_length = 0u;
	size_t mode_length = 0u;
	size_t at = 2u;
	int log = w3->tftp_wrq_rx <= 4u ||
	    (w3->tftp_wrq_rx % 1024u) == 0u;

	if (wp_w3_tftp_next_string(payload, length, &at, &filename,
	    &filename_length) != 0 ||
	    wp_w3_tftp_next_string(payload, length, &at, &mode,
	    &mode_length) != 0) {
		wp_w3_tftp_send_error(w3, node, port, 4u,
		    "Malformed request");
		return;
	}
	if (!wp_w3_chars_equal(mode, mode_length, "octet")) {
		wp_w3_tftp_send_error(w3, node, port, 4u,
		    "Only octet mode supported");
		return;
	}
	if (!wp_w3_tftp_path_is_readwrite(filename, filename_length)) {
		if (log != 0) {
			GTA4L_WIFI_LOG("w3-tftp wrq reject node=%u "
			    "port=0x%x len=%u", node, port,
			    (unsigned)length);
		}
		wp_w3_tftp_send_error(w3, node, port, 2u,
		    "Access violation");
		return;
	}
	if (wp_w3_tftp_parse_options(w3, payload, length, at, &opts,
	    node, port) != 0) {
		return;
	}
	if (opts.have_unlink != 0u) {
		if (w3->tftp_rw_name_len == filename_length &&
		    filename_length <= sizeof(w3->tftp_rw_name) &&
		    memcmp(w3->tftp_rw_name, filename,
		    filename_length) == 0) {
			w3->tftp_rw_name_len = 0u;
			w3->tftp_rw_len = 0u;
		}
		w3->tftp_write_active = 0u;
		w3->tftp_active = 0u;
		w3->tftp_pending = 0u;
		w3->tftp_wrq_requests++;
		if (log != 0) {
			GTA4L_WIFI_LOG("w3-tftp unlink len=%u",
			    (unsigned)filename_length);
		}
		if (opts.have_any != 0u) {
			(void)wp_w3_tftp_wrq_oack(w3, node, port, &opts);
		} else {
			(void)wp_w3_tftp_send_ack(w3, node, port, 0u);
		}
		return;
	}
	memcpy(w3->tftp_rw_name, filename, filename_length);
	w3->tftp_rw_name[filename_length] = 0u;
	w3->tftp_rw_name_len = (uint32_t)filename_length;
	w3->tftp_rw_len = 0u;
	w3->tftp_write_node = node;
	w3->tftp_write_port = port;
	w3->tftp_write_blksize = opts.blksize;
	w3->tftp_write_next_block = 1u;
	w3->tftp_write_active = 1u;
	w3->tftp_active = 0u;
	w3->tftp_pending = 0u;
	w3->tftp_wrq_requests++;
	if (log != 0) {
		GTA4L_WIFI_LOG("w3-tftp wrq file=%s blk=%u tsize=%u "
		    "opts=%u", w3->tftp_rw_name, opts.blksize,
		    opts.have_tsize != 0u ? opts.tsize : 0u,
		    opts.have_any);
	}
	if (opts.have_any != 0u) {
		if (wp_w3_tftp_wrq_oack(w3, node, port, &opts) != 0) {
			w3->tftp_write_active = 0u;
		}
	} else {
		(void)wp_w3_tftp_send_ack(w3, node, port, 0u);
	}
}

static void
wp_w3_tftp_data(struct wp_w3_state *w3, uint32_t node, uint32_t port,
    const uint8_t *payload, size_t length)
{
	uint16_t block;
	size_t data_length;
	int log = w3->tftp_wrq_rx <= 8u ||
	    (w3->tftp_wrq_rx % 1024u) == 0u;

	if (w3->tftp_write_active == 0u || node != w3->tftp_write_node ||
	    port != w3->tftp_write_port) {
		if (log != 0) {
			GTA4L_WIFI_LOG("w3-tftp unexpected data len=%u",
			    (unsigned)length);
		}
		return;
	}
	if (length < 4u) {
		wp_w3_tftp_send_error(w3, node, port, 4u,
		    "Malformed packet");
		return;
	}
	block = wp_get16be(payload + 2u);
	data_length = length - 4u;
	if (block == w3->tftp_write_next_block) {
		if (data_length > w3->tftp_write_blksize ||
		    w3->tftp_rw_len + data_length >
		    sizeof(w3->tftp_rw)) {
			w3->tftp_write_active = 0u;
			w3->tftp_errors++;
			GTA4L_WIFI_LOG("w3-tftp wrq overflow file=%s "
			    "len=%u block=%u", w3->tftp_rw_name,
			    w3->tftp_rw_len, block);
			wp_w3_tftp_send_error(w3, node, port, 3u,
			    "Disk full");
			return;
		}
		if (data_length != 0u) {
			memcpy(w3->tftp_rw + w3->tftp_rw_len,
			    payload + 4u, data_length);
		}
		w3->tftp_rw_len += (uint32_t)data_length;
		w3->tftp_write_next_block++;
		(void)wp_w3_tftp_send_ack(w3, node, port, block);
		if (data_length < w3->tftp_write_blksize) {
			w3->tftp_write_active = 0u;
			w3->tftp_wrq_done++;
			GTA4L_WIFI_LOG("w3-tftp wrq done file=%s bytes=%u",
			    w3->tftp_rw_name, w3->tftp_rw_len);
		}
		return;
	}
	if (block == (uint16_t)(w3->tftp_write_next_block - 1u)) {
		(void)wp_w3_tftp_send_ack(w3, node, port, block);
		return;
	}
	if (log != 0) {
		GTA4L_WIFI_LOG("w3-tftp wrq bad block=%u want=%u", block,
		    w3->tftp_write_next_block);
	}
	wp_w3_tftp_send_error(w3, node, port, 4u,
	    "Block out of sequence");
}

static void
wp_w3_tftp_rx(struct wp_w3_state *w3, uint32_t node, uint32_t port,
    const uint8_t *payload, size_t length)
{
	uint16_t opcode;

	if (length < 2u) {
		GTA4L_WIFI_LOG("w3-tftp short len=%u", (unsigned)length);
		return;
	}
	opcode = wp_get16be(payload);
	if (opcode == 1u) {
		w3->tftp_rrq_rx++;
		if (w3->tftp_rrq_rx <= 4u ||
		    (w3->tftp_rrq_rx % 1024u) == 0u) {
			wp_w3_tftp_log_packet("rrq", node, port, payload,
			    length);
		}
		wp_w3_tftp_rrq(w3, node, port, payload, length);
	} else if (opcode == 2u) {
		w3->tftp_wrq_rx++;
		if (w3->tftp_wrq_rx <= 4u ||
		    (w3->tftp_wrq_rx % 1024u) == 0u) {
			wp_w3_tftp_log_packet("wrq", node, port, payload,
			    length);
		}
		wp_w3_tftp_wrq(w3, node, port, payload, length);
	} else if (opcode == 4u) {
		if (length >= 4u) {
			wp_w3_tftp_ack(w3, node, port,
			    wp_get16be(payload + 2u));
		}
	} else if (opcode == 3u) {
		wp_w3_tftp_data(w3, node, port, payload, length);
	} else if (opcode == 5u) {
		GTA4L_WIFI_LOG("w3-tftp remote error len=%u code=%u",
		    (unsigned)length,
		    length >= 4u ? (unsigned)wp_get16be(payload + 2u) : 0u);
	} else {
		GTA4L_WIFI_LOG("w3-tftp illegal opcode=%u len=%u",
		    opcode, (unsigned)length);
		wp_w3_tftp_send_error(w3, node, port, 4u,
		    "Illegal TFTP operation");
	}
}

static void
wp_w3_glink_data_cb(void *context, const uint8_t *data, size_t length)
{
	struct wp_w3_state *w3 = context;
	struct gta4l_wifi_qrtr_header header;
	const uint8_t *payload = NULL;
	size_t payload_length = 0u;
	size_t reply_length = 0u;
	int trace = 0;
	int status;

	if (gta4l_wifi_qrtr_parse(data, length, &header, &payload,
	    &payload_length) != GTA4L_WIFI_OK) {
		GTA4L_WIFI_LOG("qrtr parse failed len=%u",
		    (unsigned)length);
		w3->glink_errors++;
		return;
	}
	w3->qrtr_rx++;
	if (w3->qrtr_trace < WP_W3_QRTR_TRACE_MAX) {
		w3->qrtr_trace++;
		trace = 1;
		GTA4L_WIFI_TRACE("qrtr rx n=%u type=%u node=%u "
		    "sport=0x%x dport=0x%x conf=%u len=%u",
		    w3->qrtr_trace, header.type, header.src_node,
		    header.src_port, header.dst_port, header.confirm_rx,
		    (unsigned)payload_length);
	}
	if (header.type == GTA4L_WIFI_QRTR_TYPE_DATA) {
		uint32_t dst_port = header.dst_port;

		if (dst_port == WP_W3_QRTR_PORT_RMTFS) {
			if (w3->rmtfs_trace < WP_W3_RMTFS_TRACE_MAX &&
			    payload_length >= GTA4L_WIFI_QMI_HEADER_SIZE) {
				w3->rmtfs_trace++;
				if (w3->rmtfs_trace <=
				    WP_W3_RMTFS_LOG_MAX) {
					GTA4L_WIFI_LOG("rmtfs rx n=%u txn=%u "
					    "id=0x%x len=%u",
					    w3->rmtfs_trace,
					    (uint32_t)payload[1] |
					    ((uint32_t)payload[2] << 8),
					    (uint32_t)payload[3] |
					    ((uint32_t)payload[4] << 8),
					    (unsigned)payload_length);
				} else {
					GTA4L_WIFI_TRACE("rmtfs rx n=%u "
					    "txn=%u id=0x%x len=%u",
					    w3->rmtfs_trace,
					    (uint32_t)payload[1] |
					    ((uint32_t)payload[2] << 8),
					    (uint32_t)payload[3] |
					    ((uint32_t)payload[4] << 8),
					    (unsigned)payload_length);
				}
			}
			wp_dsb();
			status = gta4l_wifi_rmtfs_handle(&w3->rmtfs,
			    payload, payload_length, w3->rmtfs_reply,
			    sizeof(w3->rmtfs_reply), &reply_length);
			wp_dsb();
			if (status == GTA4L_WIFI_OK) {
				uint32_t op = w3->rmtfs.last_message_id;

				w3->rmtfs_responses++;
				if (wp_w3_qrtr_send(w3,
				    GTA4L_WIFI_QRTR_TYPE_DATA,
				    WP_W3_QRTR_PORT_RMTFS, header.src_node,
				    header.src_port, w3->rmtfs_reply,
				    reply_length) != 0) {
					w3->rmtfs.errors++;
					GTA4L_WIFI_LOG("rmtfs reply send "
					    "failed op=%u", op);
				}
				if (w3->rmtfs.requests <=
				    WP_W3_RMTFS_LOG_MAX) {
					GTA4L_WIFI_LOG("rmtfs op=%u req=%u "
					    "caller=%u result=%u error=%u "
					    "dir=%u ent=%u s0=0x%x n0=%u "
					    "p0=0x%x read=%u write=%u",
					    op, w3->rmtfs.requests,
					    w3->rmtfs.last_caller,
					    w3->rmtfs.last_result,
					    w3->rmtfs.last_error,
					    w3->rmtfs.last_direction,
					    w3->rmtfs.last_entries,
					    w3->rmtfs.last_first_sector,
					    w3->rmtfs.last_first_count,
					    w3->rmtfs.last_first_phys,
					    w3->rmtfs.sectors_read,
					    w3->rmtfs.sectors_written);
				} else if ((op !=
				    GTA4L_WIFI_RMTFS_CMD_RW_IOVEC &&
				    op != GTA4L_WIFI_RMTFS_CMD_CLOSE) ||
				    (w3->rmtfs.requests % 64u) == 0u ||
				    w3->rmtfs.last_result != 0u) {
					GTA4L_WIFI_LOG("rmtfs op=%u req=%u "
					    "caller=%u result=%u error=%u "
					    "dir=%u ent=%u s0=0x%x n0=%u "
					    "p0=0x%x read=%u write=%u",
					    op, w3->rmtfs.requests,
					    w3->rmtfs.last_caller,
					    w3->rmtfs.last_result,
					    w3->rmtfs.last_error,
					    w3->rmtfs.last_direction,
					    w3->rmtfs.last_entries,
					    w3->rmtfs.last_first_sector,
					    w3->rmtfs.last_first_count,
					    w3->rmtfs.last_first_phys,
					    w3->rmtfs.sectors_read,
					    w3->rmtfs.sectors_written);
				}
			} else if (status == GTA4L_WIFI_UNSUPPORTED) {
				GTA4L_WIFI_TRACE("rmtfs unknown id=0x%x "
				    "len=%u", w3->rmtfs.last_message_id,
				    (unsigned)payload_length);
			} else {
				w3->rmtfs.errors++;
				GTA4L_WIFI_TRACE("rmtfs malformed status=%d "
				    "len=%u", status,
				    (unsigned)payload_length);
			}
		} else if (dst_port == WP_W3_QRTR_PORT_WLFW) {
			wp_w3_wlfw_rx(w3, payload, payload_length);
		} else if (dst_port == WP_W3_QRTR_PORT_PD) {
			wp_w3_servloc_rx(w3, header.src_node,
			    header.src_port, payload, payload_length);
		} else if (dst_port == WP_W3_QRTR_PORT_TFTP) {
			wp_w3_tftp_rx(w3, header.src_node,
			    header.src_port, payload, payload_length);
		} else {
			w3->qrtr_other++;
			if (w3->qrtr_other <= WP_W3_OTHER_LOG_MAX) {
				GTA4L_WIFI_LOG("qrtr data port=0x%x node=%u "
				    "port=0x%x len=%u", dst_port,
				    header.src_node, header.src_port,
				    (unsigned)payload_length);
			}
		}
		if (header.confirm_rx != 0u) {
			uint8_t resume[GTA4L_WIFI_QRTR_CTRL_SIZE];

			wp_put32le(resume + 0u,
			    GTA4L_WIFI_QRTR_TYPE_RESUME_TX);
			wp_put32le(resume + 4u,
			    GTA4L_WIFI_QRTR_LOCAL_NODE);
			wp_put32le(resume + 8u, dst_port);
			wp_put32le(resume + 12u, 0u);
			wp_put32le(resume + 16u, 0u);
			if (wp_w3_qrtr_send(w3,
			    GTA4L_WIFI_QRTR_TYPE_RESUME_TX, dst_port,
			    header.src_node, header.src_port, resume,
			    sizeof(resume)) != 0) {
				w3->glink_errors++;
			}
		}
		if (trace != 0) {
			GTA4L_WIFI_TRACE("qrtr data done port=0x%x len=%u",
			    dst_port, (unsigned)payload_length);
		}
		return;
	}
	if (header.type == GTA4L_WIFI_QRTR_TYPE_HELLO) {
		if (w3->modem_node != header.src_node ||
		    w3->hello_logged == 0u) {
			GTA4L_WIFI_LOG("qrtr hello node=%u",
			    header.src_node);
			w3->hello_logged = 1u;
		}
		w3->modem_node = header.src_node;
		if (w3->hello_sent == 0u) {
			if (wp_w3_qrtr_ctrl(w3,
			    GTA4L_WIFI_QRTR_TYPE_HELLO, 0u, 0u, 0u, 0u,
			    header.src_node) == 0) {
				w3->hello_sent = 1u;
			}
		}
		(void)wp_w3_announce_servers(w3, header.src_node);
		return;
	}
	if (header.type == GTA4L_WIFI_QRTR_TYPE_NEW_SERVER ||
	    header.type == GTA4L_WIFI_QRTR_TYPE_DEL_SERVER) {
		uint32_t service = 0u;
		uint32_t version = 0u;
		uint32_t instance = 0u;
		uint32_t node = 0u;
		uint32_t port = 0u;
		int up = 0;

		if (gta4l_wifi_qrtr_parse_server(data, length, &service,
		    &version, &instance, &node, &port, &up) !=
		    GTA4L_WIFI_OK) {
			GTA4L_WIFI_LOG("qrtr server parse failed len=%u",
			    (unsigned)length);
			w3->glink_errors++;
			return;
		}
		GTA4L_WIFI_TRACE("qrtr server svc=%u ver=%u inst=%u "
		    "node=%u port=0x%x up=%d", service, version, instance,
		    node, port, up);
		if (up != 0) {
			w3->qrtr_servers++;
		}
		if (service == GTA4L_WIFI_WLFW_SERVICE && up != 0 &&
		    w3->wlfw_known == 0u) {
			w3->wlfw_node = node;
			w3->wlfw_port = port;
			w3->wlfw_known = 1u;
			GTA4L_WIFI_LOG("wlfw server node=%u port=0x%x",
			    node, port);
		}
		return;
	}
	if (header.type == GTA4L_WIFI_QRTR_TYPE_NEW_LOOKUP) {
		static const uint32_t lookup_service[3] = {
			GTA4L_WIFI_RMTFS_SERVICE,
			GTA4L_WIFI_SERVLOC_SERVICE,
			GTA4L_WIFI_TFTP_SERVICE
		};
		static const uint32_t lookup_instance[3] = {
			1u,
			GTA4L_WIFI_SERVLOC_VERSION,
			GTA4L_WIFI_TFTP_VERSION
		};
		static const uint32_t lookup_port[3] = {
			WP_W3_QRTR_PORT_RMTFS,
			WP_W3_QRTR_PORT_PD,
			WP_W3_QRTR_PORT_TFTP
		};
		uint32_t service = 0u;
		uint32_t instance = 0u;
		unsigned int i;

		w3->qrtr_other++;
		if (payload_length >= GTA4L_WIFI_QRTR_CTRL_SIZE) {
			service = (uint32_t)payload[4] |
			    ((uint32_t)payload[5] << 8) |
			    ((uint32_t)payload[6] << 16) |
			    ((uint32_t)payload[7] << 24);
			instance = (uint32_t)payload[8] |
			    ((uint32_t)payload[9] << 8) |
			    ((uint32_t)payload[10] << 16) |
			    ((uint32_t)payload[11] << 24);
		}
		if (w3->qrtr_other <= WP_W3_OTHER_LOG_MAX) {
			GTA4L_WIFI_LOG("qrtr lookup svc=%u inst=0x%x "
			    "node=%u port=0x%x len=%u", service, instance,
			    header.src_node, header.src_port,
			    (unsigned)payload_length);
		}
		if (payload_length != GTA4L_WIFI_QRTR_CTRL_SIZE) {
			return;
		}
		for (i = 0u; i < 3u; i++) {
			if (service != 0u &&
			    service != lookup_service[i]) {
				continue;
			}
			if (instance != 0u &&
			    instance != lookup_instance[i]) {
				continue;
			}
			(void)wp_w3_qrtr_ctrl_to(w3,
			    GTA4L_WIFI_QRTR_TYPE_NEW_SERVER,
			    lookup_service[i], lookup_instance[i],
			    GTA4L_WIFI_QRTR_LOCAL_NODE, lookup_port[i],
			    header.src_node, header.src_port);
		}
		(void)wp_w3_qrtr_ctrl_to(w3,
		    GTA4L_WIFI_QRTR_TYPE_NEW_SERVER, 0u, 0u, 0u, 0u,
		    header.src_node, header.src_port);
		return;
	}
	w3->qrtr_other++;
	if (w3->qrtr_other <= WP_W3_OTHER_LOG_MAX) {
		uint32_t a = 0u;
		uint32_t b = 0u;
		uint32_t c = 0u;
		uint32_t d = 0u;

		if (payload_length >= GTA4L_WIFI_QRTR_CTRL_SIZE) {
			a = (uint32_t)payload[4] |
			    ((uint32_t)payload[5] << 8) |
			    ((uint32_t)payload[6] << 16) |
			    ((uint32_t)payload[7] << 24);
			b = (uint32_t)payload[8] |
			    ((uint32_t)payload[9] << 8) |
			    ((uint32_t)payload[10] << 16) |
			    ((uint32_t)payload[11] << 24);
			c = (uint32_t)payload[12] |
			    ((uint32_t)payload[13] << 8) |
			    ((uint32_t)payload[14] << 16) |
			    ((uint32_t)payload[15] << 24);
			d = (uint32_t)payload[16] |
			    ((uint32_t)payload[17] << 8) |
			    ((uint32_t)payload[18] << 16) |
			    ((uint32_t)payload[19] << 24);
		}
		GTA4L_WIFI_LOG("qrtr ctrl type=%u node=%u port=0x%x "
		    "len=%u a=0x%x b=0x%x c=0x%x d=0x%x", header.type,
		    header.src_node, header.src_port,
		    (unsigned)payload_length, a, b, c, d);
	}
}

static void
wp_w3_send_bdf_segment(struct wp_w3_state *w3)
{
	uint32_t remaining;
	uint32_t chunk;
	uint16_t txn;
	size_t length;
	int end;

	if (w3->bdf == NULL || w3->bdf_ready == 0u ||
	    w3->bdf_bytes == 0u || w3->wlfw_bdf_at >= w3->bdf_bytes) {
		wp_w3_wlfw_fail(w3, w3->wlfw_phase, "bdf-state");
		return;
	}
	remaining = w3->bdf_bytes - w3->wlfw_bdf_at;
	chunk = remaining > GTA4L_WIFI_WLFW_MAX_DATA ?
	    GTA4L_WIFI_WLFW_MAX_DATA : remaining;
	end = chunk == remaining;
	txn = ++w3->wlfw_txn;
	length = gta4l_wifi_wlfw_bdf_download(w3->wlfw_msg,
	    sizeof(w3->wlfw_msg), txn, w3->bdf_bytes, w3->wlfw_bdf_seg,
	    w3->bdf + w3->wlfw_bdf_at, chunk, end);
	if (length == 0u) {
		wp_w3_wlfw_fail(w3, w3->wlfw_phase, "bdf-build");
		return;
	}
	GTA4L_WIFI_TRACE("wlfw-bdf seg=%u chunk=%u at=%u/%u end=%d",
	    w3->wlfw_bdf_seg, chunk, w3->wlfw_bdf_at, w3->bdf_bytes, end);
	w3->wlfw_bdf_last_end = end != 0 ? 1u : 0u;
	w3->wlfw_bdf_at += chunk;
	w3->wlfw_bdf_seg++;
	(void)wp_w3_wlfw_send(w3, GTA4L_WIFI_WLFW_BDF_DOWNLOAD_REQ, txn,
	    w3->wlfw_msg, length, WP_W3_PH_BDF);
}

static void
wp_w3_wlfw_start(struct wp_w3_state *w3)
{
	uint16_t txn = ++w3->wlfw_txn;
	size_t length;

	GTA4L_WIFI_LOG("wlfw-start node=%u port=0x%x client=0x%x",
	    w3->wlfw_node, w3->wlfw_port, GTA4L_WIFI_WLFW_CLIENT_ID);
	length = gta4l_wifi_wlfw_ind_register(w3->wlfw_msg,
	    sizeof(w3->wlfw_msg), txn, GTA4L_WIFI_WLFW_CLIENT_ID, 1, 1,
	    0);
	if (length == 0u) {
		wp_w3_wlfw_fail(w3, w3->wlfw_phase, "ind-build");
		return;
	}
	(void)wp_w3_wlfw_send(w3, GTA4L_WIFI_WLFW_IND_REGISTER_REQ, txn,
	    w3->wlfw_msg, length, WP_W3_PH_IND_REG);
}

static void
wp_w3_wlfw_step(struct wp_w3_state *w3)
{
	struct gta4l_wifi_qmi_message message;
	uint16_t error = 0u;
	uint8_t phase = w3->wlfw_phase;
	int status;

	if (w3->wlfw_phase == WP_W3_PH_DONE ||
	    w3->wlfw_phase == WP_W3_PH_FAILED || w3->wlfw_failed != 0u) {
		return;
	}
	if (w3->wlfw_known == 0u || w3->glink.channel_up == 0u) {
		return;
	}
	if (phase == WP_W3_PH_IDLE) {
		wp_w3_wlfw_start(w3);
		return;
	}
	if (phase == WP_W3_PH_MSA_DELAY) {
		if (wp_w3_now_ms() - w3->wlfw_wait_started < 20u) {
			return;
		}
		{
			uint16_t txn = ++w3->wlfw_txn;
			size_t length = gta4l_wifi_wlfw_msa_ready(
			    w3->wlfw_msg, sizeof(w3->wlfw_msg), txn);

			if (length == 0u) {
				wp_w3_wlfw_fail(w3, phase, "msa-ready-build");
				return;
			}
			(void)wp_w3_wlfw_send(w3,
			    GTA4L_WIFI_WLFW_MSA_READY_REQ, txn,
			    w3->wlfw_msg, length, WP_W3_PH_MSA_READY);
		}
		return;
	}
	if (phase == WP_W3_PH_WAIT_MSA_IND ||
	    phase == WP_W3_PH_WAIT_FW_IND) {
		uint8_t ready = phase == WP_W3_PH_WAIT_MSA_IND ?
		    w3->wlfw_msa_ready_ind : w3->wlfw_fw_ready_ind;

		if (ready == 0u) {
			if (wp_w3_now_ms() - w3->wlfw_wait_started >=
			    WP_W3_WLFW_TIMEOUT_MS) {
				wp_w3_wlfw_fail(w3, phase, "ind-timeout");
			}
			return;
		}
		if (phase == WP_W3_PH_WAIT_MSA_IND) {
			if (w3->bdf_ready == 0u || w3->bdf == NULL) {
				wp_w3_wlfw_fail(w3, phase, "bdf-missing");
				return;
			}
			GTA4L_WIFI_LOG("wlfw-bdf-only file=bdwlan.bin "
			    "bytes=%u", w3->bdf_bytes);
			w3->wlfw_bdf_at = 0u;
			w3->wlfw_bdf_seg = 0u;
			wp_w3_send_bdf_segment(w3);
		} else {
			struct gta4l_wifi_wlan_cfg config;
			uint16_t txn = ++w3->wlfw_txn;
			size_t length;

			GTA4L_WIFI_LOG("wlfw-fw-ready");
			memset(&config, 0, sizeof(config));
			config.tgt = wp_w3_wlan_tgt;
			config.tgt_count = sizeof(wp_w3_wlan_tgt) /
			    sizeof(wp_w3_wlan_tgt[0]);
			config.svc = wp_w3_wlan_svc;
			config.svc_count = sizeof(wp_w3_wlan_svc) /
			    sizeof(wp_w3_wlan_svc[0]);
			config.shadow = wp_w3_wlan_shadow;
			config.shadow_count =
			    sizeof(wp_w3_wlan_shadow) /
			    sizeof(wp_w3_wlan_shadow[0]);
			length = gta4l_wifi_wlfw_wlan_cfg(w3->wlfw_msg,
			    sizeof(w3->wlfw_msg), txn, &config);
			if (length == 0u) {
				wp_w3_wlfw_fail(w3, phase, "cfg-build");
				return;
			}
			GTA4L_WIFI_LOG("wlfw-wlan-cfg ce=%u svc=%u "
			    "shadow=%u len=%u", (unsigned)config.tgt_count,
			    (unsigned)config.svc_count,
			    (unsigned)config.shadow_count,
			    (unsigned)length);
			(void)wp_w3_wlfw_send(w3,
			    GTA4L_WIFI_WLFW_WLAN_CFG_REQ, txn,
			    w3->wlfw_msg, length, WP_W3_PH_WLAN_CFG);
		}
		return;
	}
	if (phase != WP_W3_PH_IND_REG && phase != WP_W3_PH_HOST_CAP &&
	    phase != WP_W3_PH_MSA_INFO && phase != WP_W3_PH_MSA_READY &&
	    phase != WP_W3_PH_CAP && phase != WP_W3_PH_BDF &&
	    phase != WP_W3_PH_CAL && phase != WP_W3_PH_WLAN_CFG &&
	    phase != WP_W3_PH_WLAN_MODE) {
		wp_w3_wlfw_fail(w3, phase, "phase");
		return;
	}
	if (w3->wlfw_resp_ready == 0u) {
		uint64_t waited = wp_w3_now_ms() - w3->wlfw_wait_started;

		if (waited >= WP_W3_WLFW_TIMEOUT_MS) {
			GTA4L_WIFI_TRACE("wlfw-timeout id=0x%x txn=%u "
			    "phase=%u waited=%u", w3->wlfw_want_id,
			    w3->wlfw_want_txn, phase, (unsigned)waited);
			wp_w3_wlfw_fail(w3, phase, "resp-timeout");
		}
		return;
	}
	w3->wlfw_resp_ready = 0u;
	status = gta4l_wifi_qmi_parse(w3->wlfw_resp, w3->wlfw_resp_len,
	    &message);
	if (status != GTA4L_WIFI_OK) {
		wp_w3_wlfw_fail(w3, phase, "resp-parse");
		return;
	}
	status = gta4l_wifi_qmi_response(&message, w3->wlfw_want_txn,
	    w3->wlfw_want_id, &error);
	GTA4L_WIFI_TRACE("wlfw-resp phase=%u id=0x%x status=%d error=%u "
	    "len=%u", phase, w3->wlfw_want_id, status, error,
	    w3->wlfw_resp_len);
	switch (phase) {
	case WP_W3_PH_IND_REG:
		{
			const uint8_t *value = NULL;
			uint16_t value_length = 0u;
			uint64_t fw_status = 0u;
			uint16_t txn;
			size_t length;
			unsigned int i;

			if (status != GTA4L_WIFI_OK) {
				wp_w3_wlfw_fail(w3, phase, "ind");
				return;
			}
			if (gta4l_wifi_qmi_tlv(&message, 0x10u, &value,
			    &value_length) == GTA4L_WIFI_OK &&
			    value_length >= 8u) {
				for (i = 0u; i < 8u; i++) {
					fw_status |= (uint64_t)value[i] <<
					    (8u * i);
				}
			}
			GTA4L_WIFI_LOG("wlfw-registered fw-status=0x%llx",
			    (unsigned long long)fw_status);
			txn = ++w3->wlfw_txn;
			length = gta4l_wifi_wlfw_host_cap(w3->wlfw_msg,
			    sizeof(w3->wlfw_msg), txn, 0u);
			if (length == 0u) {
				wp_w3_wlfw_fail(w3, phase, "host-cap-build");
				return;
			}
			(void)wp_w3_wlfw_send(w3,
			    GTA4L_WIFI_WLFW_HOST_CAP_REQ, txn,
			    w3->wlfw_msg, length, WP_W3_PH_HOST_CAP);
		}
		break;
	case WP_W3_PH_HOST_CAP:
		{
			uint16_t txn;
			size_t length;

			if (status != GTA4L_WIFI_OK &&
			    !(status == GTA4L_WIFI_REMOTE &&
			    error == GTA4L_WIFI_QMI_ERR_NOT_SUPPORTED)) {
				wp_w3_wlfw_fail(w3, phase, "host-cap");
				return;
			}
			if (status == GTA4L_WIFI_REMOTE) {
				GTA4L_WIFI_LOG("wlfw-host-cap unsupported "
				    "ignored");
			}
			txn = ++w3->wlfw_txn;
			length = gta4l_wifi_wlfw_msa_info(w3->wlfw_msg,
			    sizeof(w3->wlfw_msg), txn,
			    GTA4L_WIFI_MSA_BASE, GTA4L_WIFI_MSA_SIZE);
			if (length == 0u) {
				wp_w3_wlfw_fail(w3, phase, "msa-info-build");
				return;
			}
			(void)wp_w3_wlfw_send(w3,
			    GTA4L_WIFI_WLFW_MSA_INFO_REQ, txn,
			    w3->wlfw_msg, length, WP_W3_PH_MSA_INFO);
		}
		break;
	case WP_W3_PH_MSA_INFO:
		{
			struct gta4l_wifi_wlfw_msa_region
			    regions[16];
			size_t count = 0u;
			size_t i;
			int parse;

			if (status != GTA4L_WIFI_OK) {
				wp_w3_wlfw_fail(w3, phase, "msa-info");
				return;
			}
			parse = gta4l_wifi_wlfw_parse_msa_info(&message,
			    GTA4L_WIFI_MSA_BASE, GTA4L_WIFI_MSA_SIZE,
			    regions, 16u, &count);
			if (parse != GTA4L_WIFI_OK) {
				wp_w3_wlfw_fail(w3, phase, "msa-parse");
				return;
			}
			GTA4L_WIFI_LOG("wlfw-msa-info regions=%u",
			    (unsigned)count);
			for (i = 0u; i < count && i < 8u; i++) {
				GTA4L_WIFI_LOG("wlfw-msa-region idx=%u "
				    "addr=0x%llx size=0x%x secure=%u",
				    (unsigned)i,
				    (unsigned long long)regions[i].address,
				    regions[i].size, regions[i].secure);
			}
			w3->wlfw_wait_started = wp_w3_now_ms();
			w3->wlfw_phase = WP_W3_PH_MSA_DELAY;
		}
		break;
	case WP_W3_PH_MSA_READY:
		{
			struct gta4l_wifi_qmi_builder builder;
			uint16_t txn;
			size_t length;

			if (status != GTA4L_WIFI_OK) {
				wp_w3_wlfw_fail(w3, phase, "msa-ready");
				return;
			}
			txn = ++w3->wlfw_txn;
			gta4l_wifi_qmi_begin(&builder, w3->wlfw_msg,
			    sizeof(w3->wlfw_msg), GTA4L_WIFI_QMI_REQUEST,
			    txn, GTA4L_WIFI_WLFW_CAP_REQ);
			length = gta4l_wifi_qmi_finish(&builder);
			if (length == 0u) {
				wp_w3_wlfw_fail(w3, phase, "cap-build");
				return;
			}
			(void)wp_w3_wlfw_send(w3,
			    GTA4L_WIFI_WLFW_CAP_REQ, txn,
			    w3->wlfw_msg, length, WP_W3_PH_CAP);
		}
		break;
	case WP_W3_PH_CAP:
		{
			int parse;

			if (status != GTA4L_WIFI_OK) {
				wp_w3_wlfw_fail(w3, phase, "cap");
				return;
			}
			parse = gta4l_wifi_wlfw_parse_cap(&message,
			    &w3->cap);
			if (parse != GTA4L_WIFI_OK) {
				wp_w3_wlfw_fail(w3, phase, "cap-parse");
				return;
			}
			GTA4L_WIFI_LOG("wlfw-cap chip=0x%x family=0x%x "
			    "board=0x%x soc=0x%x fw=0x%x ts=%s build=%s",
			    w3->cap.chip_id, w3->cap.chip_family,
			    w3->cap.board_id, w3->cap.soc_id,
			    w3->cap.fw_version,
			    w3->cap.fw_build_timestamp,
			    w3->cap.fw_build_id);
			w3->wlfw_wait_started = wp_w3_now_ms();
			w3->wlfw_phase = WP_W3_PH_WAIT_MSA_IND;
		}
		break;
	case WP_W3_PH_BDF:
		{
			int accepted = status == GTA4L_WIFI_OK ||
			    (w3->wlfw_bdf_last_end != 0u &&
			    status == GTA4L_WIFI_REMOTE &&
			    error == GTA4L_WIFI_QMI_ERR_MALFORMED_MSG);
			uint16_t txn;
			size_t length;

			if (!accepted) {
				GTA4L_WIFI_LOG("wlfw-bdf refused seg=%u "
				    "end=%u status=%d error=%u",
				    w3->wlfw_bdf_seg - 1u,
				    w3->wlfw_bdf_last_end, status, error);
				wp_w3_wlfw_fail(w3, phase, "bdf");
				return;
			}
			if (status == GTA4L_WIFI_REMOTE) {
				GTA4L_WIFI_LOG("wlfw-bdf final malformed "
				    "accepted seg=%u",
				    w3->wlfw_bdf_seg - 1u);
			}
			if (w3->wlfw_bdf_at < w3->bdf_bytes) {
				wp_w3_send_bdf_segment(w3);
				return;
			}
			GTA4L_WIFI_LOG("wlfw-bdf done segments=%u bytes=%u",
			    w3->wlfw_bdf_seg, w3->bdf_bytes);
			txn = ++w3->wlfw_txn;
			length = gta4l_wifi_wlfw_cal_report(w3->wlfw_msg,
			    sizeof(w3->wlfw_msg), txn);
			if (length == 0u) {
				wp_w3_wlfw_fail(w3, phase, "cal-build");
				return;
			}
			(void)wp_w3_wlfw_send(w3,
			    GTA4L_WIFI_WLFW_CAL_REPORT_REQ, txn,
			    w3->wlfw_msg, length, WP_W3_PH_CAL);
		}
		break;
	case WP_W3_PH_CAL:
		if (status != GTA4L_WIFI_OK) {
			wp_w3_wlfw_fail(w3, phase, "cal");
			return;
		}
		w3->wlfw_wait_started = wp_w3_now_ms();
		w3->wlfw_phase = WP_W3_PH_WAIT_FW_IND;
		break;
	case WP_W3_PH_WLAN_CFG:
		{
			uint16_t txn;
			size_t length;

			if (status != GTA4L_WIFI_OK) {
				wp_w3_wlfw_fail(w3, phase, "wlan-cfg");
				return;
			}
			txn = ++w3->wlfw_txn;
			length = gta4l_wifi_wlfw_wlan_mode(w3->wlfw_msg,
			    sizeof(w3->wlfw_msg), txn,
			    GTA4L_WIFI_WLFW_MODE_MISSION, 1, 0u);
			if (length == 0u) {
				wp_w3_wlfw_fail(w3, phase, "wlan-mode-build");
				return;
			}
			(void)wp_w3_wlfw_send(w3,
			    GTA4L_WIFI_WLFW_WLAN_MODE_REQ, txn,
			    w3->wlfw_msg, length, WP_W3_PH_WLAN_MODE);
		}
		break;
	case WP_W3_PH_WLAN_MODE:
		if (status != GTA4L_WIFI_OK) {
			wp_w3_wlfw_fail(w3, phase, "wlan-mode");
			return;
		}
		GTA4L_WIFI_LOG("wlfw-mission ok mode=%u",
		    GTA4L_WIFI_WLFW_MODE_MISSION);
		w3->wlfw_phase = WP_W3_PH_DONE;
		break;
	default:
		wp_w3_wlfw_fail(w3, phase, "phase");
		break;
	}
}

static int
wp_w3_fat_read_cb(void *context, uint64_t offset, void *destination,
    uint32_t bytes)
{
	struct wp_w3_fat_bound *bound = context;

	if (bound == NULL || bound->w2 == NULL ||
	    offset > bound->limit || bytes > bound->limit - offset) {
		return 1;
	}
	return wp_fw_read_cb(&bound->w2->fw, offset, destination, bytes);
}

static int
wp_w3_ranges_overlap(uint64_t a, uint64_t a_bytes, uint64_t b,
    uint64_t b_bytes)
{
	if (a_bytes == 0u || b_bytes == 0u) {
		return 0;
	}
	return a <= b ? a_bytes > b - a : b_bytes > a - b;
}

static int
wp_w3_rmtfs_clear(const boot_args *args, const PE_Video *video)
{
	uint64_t video_bytes;

	if (args == NULL || args->memSize == 0u) {
		return 0;
	}
	if (wp_w3_ranges_overlap(WP_W3_RMTFS_BASE, WP_W3_RMTFS_SIZE,
	    args->physBase, args->memSize)) {
		return 0;
	}
	if (video == NULL || video->v_baseAddr == 0u ||
	    video->v_rowBytes == 0u || video->v_height == 0u) {
		return 1;
	}
	if (video->v_rowBytes > UINT64_MAX / video->v_height) {
		return 0;
	}
	video_bytes = (uint64_t)video->v_rowBytes * video->v_height;
	return !wp_w3_ranges_overlap(WP_W3_RMTFS_BASE,
	    WP_W3_RMTFS_SIZE, video->v_baseAddr, video_bytes);
}

static int
wp_w3_assign_rmtfs(struct wp_w3_state *w3)
{
	static const uint32_t from[1] = { GTA4L_WIFI_VMID_HLOS };
	struct gta4l_wifi_scm_vmperm to[3];
	struct gta4l_wifi_scm_call call;
	struct wp_smc_result result;
	PE_Video video;
	int ok = 0;
	int status;

	memset(&video, 0, sizeof(video));
	(void)PE_current_console(&video);
	if (!wp_w3_rmtfs_clear((const boot_args *)PE_state.bootArgs,
	    &video)) {
		GTA4L_WIFI_LOG("w3-rmtfs region busy");
		return 0;
	}
	to[0].vmid = GTA4L_WIFI_VMID_HLOS;
	to[0].perm = GTA4L_WIFI_SCM_PERM_RW;
	to[1].vmid = GTA4L_WIFI_VMID_MSS_MSA;
	to[1].perm = GTA4L_WIFI_SCM_PERM_RW;
	to[2].vmid = GTA4L_WIFI_VMID_NAV;
	to[2].perm = GTA4L_WIFI_SCM_PERM_RW;
	w3->scm_page = IOMallocContiguous(4096u, 4096u, &w3->scm_pa);
	if (w3->scm_page == NULL || w3->scm_pa == 0u) {
		GTA4L_WIFI_LOG("w3-assign meta-alloc=0");
		return 0;
	}
	w3->shared_pa = (uint64_t)WP_W3_RMTFS_BASE + WP_W3_RMTFS_GUARD;
	w3->shared = (uint8_t *)(uintptr_t)ml_io_map_unmappable(
	    (vm_offset_t)w3->shared_pa, WP_W3_RMTFS_MAP_SIZE,
	    WP_W3_RMTFS_WCOMB);
	if (w3->shared == NULL) {
		GTA4L_WIFI_LOG("w3-rmtfs map=0");
		return 0;
	}
	memset(w3->scm_page, 0, 4096u);
	memset(w3->shared, 0, WP_W3_RMTFS_MAP_SIZE);
	wp_dsb();
	status = gta4l_wifi_scm_assign_mem(w3->scm_page, w3->scm_pa,
	    w3->shared_pa, WP_W3_RMTFS_MAP_SIZE, from, 1u, to, 3u,
	    &call);
	if (status != GTA4L_WIFI_OK) {
		GTA4L_WIFI_LOG("w3-assign build=%d", status);
		return 0;
	}
	FlushPoC_DcacheRegion((vm_offset_t)(uintptr_t)w3->scm_page, 4096u);
	wp_dsb();
	result = wp_scm_call(&call);
	ok = gta4l_wifi_scm_call_ok(result.x0, result.x1);
	GTA4L_WIFI_LOG("w3-assign fn=0x%llx arginfo=0x%llx status=%d "
	    "result=0x%llx ok=%d base=0x%llx size=0x%x",
	    (unsigned long long)call.function,
	    (unsigned long long)call.arginfo, (int)result.x0,
	    (unsigned long long)result.x1, ok,
	    (unsigned long long)w3->shared_pa, WP_W3_RMTFS_MAP_SIZE);
	if (!ok) {
		return 0;
	}
	return 1;
}

static void
wp_w3_cleanup(struct wp_w3_state *w3)
{
	unsigned int i;

	for (i = 0u; i < WP_W3_EFS_FILES; i++) {
		if (w3->efs_data[i] != NULL) {
			IOFreeAligned(w3->efs_data[i], w3->efs_bytes[i]);
			w3->efs_data[i] = NULL;
			w3->efs_bytes[i] = 0u;
		}
	}
	if (w3->bdf != NULL) {
		IOFreeAligned(w3->bdf, w3->bdf_bytes);
		w3->bdf = NULL;
		w3->bdf_bytes = 0u;
		w3->bdf_ready = 0u;
	}
	if (w3->wlanmdsp != NULL) {
		IOFreeAligned(w3->wlanmdsp, w3->wlanmdsp_bytes);
		w3->wlanmdsp = NULL;
		w3->wlanmdsp_bytes = 0u;
	}
	if (w3->modemuw != NULL) {
		IOFreeAligned(w3->modemuw, w3->modemuw_bytes);
		w3->modemuw = NULL;
		w3->modemuw_bytes = 0u;
	}
	if (w3->modemr != NULL) {
		IOFreeAligned(w3->modemr, w3->modemr_bytes);
		w3->modemr = NULL;
		w3->modemr_bytes = 0u;
	}
	for (i = 0u; i < WP_W3_MCFG_FILES; i++) {
		if (w3->mcfg_data[i] != NULL) {
			IOFreeAligned(w3->mcfg_data[i],
			    w3->mcfg_bytes[i] != 0u ?
			    w3->mcfg_bytes[i] : 1u);
			w3->mcfg_data[i] = NULL;
			w3->mcfg_bytes[i] = 0u;
		}
	}
	if (w3->scm_page != NULL) {
		IOFreeContiguous(w3->scm_page, 4096u);
		w3->scm_page = NULL;
		w3->scm_pa = 0u;
	}
	if (w3->shared != NULL) {
		ml_io_unmap((vm_offset_t)(uintptr_t)w3->shared,
		    WP_W3_RMTFS_MAP_SIZE);
		w3->shared = NULL;
		w3->shared_pa = 0u;
	}
}

static int
wp_w3_preload_pin(struct wp_w2_state *w2,
    struct gta4l_wifi_fat_fs *fs, const char *name, const char *path,
    uint8_t **out_data, uint32_t *out_bytes)
{
	const struct gta4l_wifi_firmware_pin *pin;
	uint32_t alloc_bytes;
	uint32_t got = 0u;
	int status;

	(void)w2;
	pin = gta4l_wifi_firmware_pin_find(name);
	if (pin == NULL) {
		GTA4L_WIFI_LOG("w3-tftp file=%s pin=0", name);
		return 0;
	}
	alloc_bytes = pin->bytes != 0u ? pin->bytes : 1u;
	*out_data = IOMallocAligned(alloc_bytes, 4096u);
	if (*out_data == NULL) {
		GTA4L_WIFI_LOG("w3-tftp file=%s alloc=0", name);
		return 0;
	}
	status = gta4l_wifi_fat_read_pinned(fs, path, *out_data,
	    pin->bytes, pin, &got);
	GTA4L_WIFI_LOG("w3-tftp file=%s status=%d bytes=%u pin=%u",
	    name, status, got, pin->bytes);
	if (status != GTA4L_WIFI_OK) {
		IOFreeAligned(*out_data, alloc_bytes);
		*out_data = NULL;
		return 0;
	}
	*out_bytes = pin->bytes;
	return 1;
}

static int
wp_w3_preload(struct wp_w2_state *w2, struct wp_w3_state *w3)
{
	const struct gta4l_wifi_firmware_pin *pin;
	struct gta4l_wifi_fat_fs modem_fat;
	struct gta4l_wifi_gpt_partition partition;
	uint64_t partition_bytes;
	uint32_t got = 0u;
	uint32_t i;
	int rc;
	int status;

	memset(w3, 0, sizeof(*w3));
	w3->w2 = w2;
	modem_fat = w2->fat;
	if (wp_w3_assign_rmtfs(w3) == 0) {
		GTA4L_WIFI_LOG("w3-preload assign failed");
		wp_w3_cleanup(w3);
		return 0;
	}
	gta4l_wifi_rmtfs_init(&w3->rmtfs, w3->shared, w3->shared_pa,
	    WP_W3_RMTFS_MAP_SIZE);
	for (i = 0u; i < WP_W3_EFS_FILES; i++) {
		const struct wp_w3_efs_spec *spec =
		    &wp_w3_efs_specs[i];

		status = gta4l_wifi_gpt_find(&w2->io, spec->partition,
		    &partition);
		if (status != GTA4L_WIFI_OK) {
			GTA4L_WIFI_LOG("w3-efs part=%s gpt=%d",
			    spec->partition, status);
			wp_w3_cleanup(w3);
			return 0;
		}
		partition_bytes = (partition.last_lba -
		    partition.first_lba + 1u) * partition.sector_size;
		if (partition_bytes < spec->bytes) {
			GTA4L_WIFI_LOG("w3-efs part=%s short=%llu want=%u",
			    spec->partition,
			    (unsigned long long)partition_bytes,
			    spec->bytes);
			wp_w3_cleanup(w3);
			return 0;
		}
		w3->efs_data[i] = IOMallocAligned(spec->bytes, 4096u);
		if (w3->efs_data[i] == NULL) {
			GTA4L_WIFI_LOG("w3-efs part=%s alloc=0",
			    spec->partition);
			wp_w3_cleanup(w3);
			return 0;
		}
		w3->efs_bytes[i] = spec->bytes;
		rc = wp_fw_read_cb(&w2->fw,
		    partition.first_lba * partition.sector_size,
		    w3->efs_data[i], spec->bytes);
		GTA4L_WIFI_LOG("w3-efs part=%s bytes=%u rc=%d",
		    spec->partition, spec->bytes, rc);
		if (rc != 0) {
			wp_w3_cleanup(w3);
			return 0;
		}
		status = gta4l_wifi_rmtfs_add_file(&w3->rmtfs, spec->path,
		    w3->efs_data[i], w3->efs_bytes[i]);
		if (status != GTA4L_WIFI_OK) {
			GTA4L_WIFI_LOG("w3-efs part=%s add=%d",
			    spec->partition, status);
			wp_w3_cleanup(w3);
			return 0;
		}
	}
	if (wp_w3_preload_pin(w2, &modem_fat, "modemr.jsn",
	    "image/modemr.jsn", &w3->modemr, &w3->modemr_bytes) == 0) {
		wp_w3_cleanup(w3);
		return 0;
	}
	status = gta4l_wifi_gpt_find(&w2->io, "apnhlos", &partition);
	if (status != GTA4L_WIFI_OK) {
		GTA4L_WIFI_LOG("w3-bdf gpt=%d", status);
		wp_w3_cleanup(w3);
		return 0;
	}
	{
		uint8_t boot[GTA4L_WIFI_SECTOR_BYTES];
		uint64_t partition_start =
		    partition.first_lba * partition.sector_size;
		uint64_t mount_bytes;
		uint32_t total_sectors;

		partition_bytes = (partition.last_lba -
		    partition.first_lba + 1u) * partition.sector_size;
		GTA4L_WIFI_LOG("w3-bdf part=apnhlos bytes=%llu "
		    "sectors=%llu", (unsigned long long)partition_bytes,
		    (unsigned long long)(partition.last_lba -
		    partition.first_lba + 1u));
		rc = wp_fw_read_cb(&w2->fw, partition_start, boot,
		    sizeof(boot));
		if (rc != 0) {
			GTA4L_WIFI_LOG("w3-bdf boot rc=%d", rc);
			wp_w3_cleanup(w3);
			return 0;
		}
		total_sectors = (uint32_t)boot[19] |
		    ((uint32_t)boot[20] << 8);
		if (total_sectors == 0u) {
			total_sectors = (uint32_t)boot[32] |
			    ((uint32_t)boot[33] << 8) |
			    ((uint32_t)boot[34] << 16) |
			    ((uint32_t)boot[35] << 24);
		}
		mount_bytes = partition_bytes;
		if (total_sectors != 0u &&
		    (uint64_t)total_sectors *
		    GTA4L_WIFI_SECTOR_BYTES > mount_bytes) {
			mount_bytes = (uint64_t)total_sectors *
			    GTA4L_WIFI_SECTOR_BYTES;
			GTA4L_WIFI_LOG("w3-bdf fat-claim=%llu part=%llu",
			    (unsigned long long)mount_bytes,
			    (unsigned long long)partition_bytes);
		}
		w3->apn_bound.w2 = w2;
		w3->apn_bound.limit = partition_start + partition_bytes;
		w3->apn_io.context = &w3->apn_bound;
		w3->apn_io.bytes = 0u;
		w3->apn_io.read = wp_w3_fat_read_cb;
		status = gta4l_wifi_fat_mount(&w3->apn_io,
		    partition_start, mount_bytes, &w2->fat);
	}
	if (status != GTA4L_WIFI_OK) {
		GTA4L_WIFI_LOG("w3-bdf fat=%d", status);
		wp_w3_cleanup(w3);
		return 0;
	}
	pin = gta4l_wifi_firmware_pin_find("bdwlan.bin");
	if (pin == NULL) {
		GTA4L_WIFI_LOG("w3-bdf pin=0");
		wp_w3_cleanup(w3);
		return 0;
	}
	w3->bdf = IOMallocAligned(pin->bytes, 4096u);
	if (w3->bdf == NULL) {
		GTA4L_WIFI_LOG("w3-bdf alloc=0");
		wp_w3_cleanup(w3);
		return 0;
	}
	w3->bdf_bytes = pin->bytes;
	status = gta4l_wifi_fat_read_pinned(&w2->fat, "image/bdwlan.bin",
	    w3->bdf, pin->bytes, pin, &got);
	GTA4L_WIFI_LOG("w3-bdf file=bdwlan.bin status=%d bytes=%u pin=%u",
	    status, got, pin->bytes);
	if (status != GTA4L_WIFI_OK) {
		wp_w3_cleanup(w3);
		return 0;
	}
	w3->bdf_ready = 1u;
	if (wp_w3_preload_pin(w2, &w2->fat, "wlanmdsp.mbn",
	    "image/wlanmdsp.mbn", &w3->wlanmdsp,
	    &w3->wlanmdsp_bytes) == 0 ||
	    wp_w3_preload_pin(w2, &w2->fat, "modemuw.jsn",
	    "image/modemuw.jsn", &w3->modemuw,
	    &w3->modemuw_bytes) == 0) {
		wp_w3_cleanup(w3);
		return 0;
	}
	for (i = 0u; i < WP_W3_MCFG_FILES; i++) {
		if (wp_w3_preload_pin(w2, &modem_fat,
		    wp_w3_mcfg_specs[i].name,
		    wp_w3_mcfg_specs[i].fat_path,
		    &w3->mcfg_data[i], &w3->mcfg_bytes[i]) == 0) {
			wp_w3_cleanup(w3);
			return 0;
		}
	}
	GTA4L_WIFI_LOG("w3-preload ok efs=%u bdf=%u tftp=%u mcfg=%u "
	    "rmtfs=0x%llx+0x%x", WP_W3_EFS_FILES, w3->bdf_bytes,
	    w3->wlanmdsp_bytes + w3->modemuw_bytes + w3->modemr_bytes,
	    WP_W3_MCFG_FILES, (unsigned long long)w3->shared_pa,
	    WP_W3_RMTFS_MAP_SIZE);
	return 1;
}

static int
wp_w3_find_glink(struct wp_w2_state *w2, struct gta4l_wifi_smem_item *desc,
    struct gta4l_wifi_smem_item *tx, struct gta4l_wifi_smem_item *rx)
{
	int status;

	status = gta4l_wifi_smem_parse_layout(&w2->smem_reader,
	    &w2->smem_layout);
	if (status != GTA4L_WIFI_OK) {
		return status;
	}
	if (gta4l_wifi_smem_find_item(&w2->smem_reader,
	    &w2->smem_layout, GTA4L_WIFI_SMEM_HOST_MODEM,
	    GTA4L_WIFI_SMEM_HOST_APPS, GTA4L_WIFI_GLINK_ITEM_DESC,
	    desc) != GTA4L_WIFI_OK) {
		return GTA4L_WIFI_ABSENT;
	}
	if (gta4l_wifi_smem_find_item(&w2->smem_reader,
	    &w2->smem_layout, GTA4L_WIFI_SMEM_HOST_MODEM,
	    GTA4L_WIFI_SMEM_HOST_APPS, GTA4L_WIFI_GLINK_ITEM_TX,
	    tx) != GTA4L_WIFI_OK) {
		return GTA4L_WIFI_ABSENT;
	}
	return gta4l_wifi_smem_find_item(&w2->smem_reader,
	    &w2->smem_layout, GTA4L_WIFI_SMEM_HOST_MODEM,
	    GTA4L_WIFI_SMEM_HOST_APPS, GTA4L_WIFI_GLINK_ITEM_RX,
	    rx);
}

static int
wp_w3_complete(const struct wp_w3_state *w3)
{
	return w3->wlfw_phase == WP_W3_PH_DONE &&
	    w3->wlfw_failed == 0u && w3->glink.channel_up != 0u &&
	    w3->glink.failed == 0u;
}

/* ---- W4 stage-1 SMMU, WCN3990 CE/HTC/WMI-TLV/HTT and passive scan ----
 * Adapted from chiba233/Trogdor-ipadOS (BSD-2-Clause) commit
 * dc4041a8c0d3f411eb39ae9a38971764322c4bbd with the Coachz bypass physical
 * addresses replaced by the gta4l IOVA pool behind a real qsmmu-v500
 * stage-1 context bank, polled CEs (no GIC), and no join/WPA code.
 */
#define WP_W4_CE_MAP_BASE (GTA4L_WIFI_WLAN_BASE + GTA4L_WIFI_CE_OFFSET)
#define WP_W4_CE_MAP_BYTES 0x0000d000u
#define WP_W4_CE_WRAPPER_OFFSET 0x0000c000u
#define WP_W4_SHADOW_MAP_BASE (GTA4L_WIFI_WLAN_BASE + 0x00032000u)
#define WP_W4_SHADOW_MAP_BYTES 0x00001000u
#define WP_W4_POOL_FLAGS 6u
#define WP_W4_POLL_MS 1u
#define WP_W4_SUMMARY_MS 2000u
#define WP_W4_TABLES_ALLOC 0x00007000u
#define WP_W4_TABLE_FLUSH_BYTES 0x00006000u
#define WP_W4_HTC_READY_TIMEOUT_MS 2000u
#define WP_W4_HTC_CONNECT_TIMEOUT_MS 1000u
#define WP_W4_SERVICE_READY_TIMEOUT_MS 5000u
#define WP_W4_WMI_READY_TIMEOUT_MS 5000u
#define WP_W4_HTT_VERSION_TIMEOUT_MS 1000u
#define WP_W4_WMI_CREDIT_TIMEOUT_MS 5000u
#define WP_W4_SCAN_DELAY_MS 100u
#define WP_W4_SCAN_TIMEOUT_MS 15000u
#define WP_W4_WMI_TX_BYTES 1200u
#define WP_W4_WMI_EVENT_SLOTS 12u
#define WP_W4_BSS_SLOTS 64u
#define WP_W4_EP_COUNT GTA4L_WIFI_HTC_MAX_ENDPOINTS
#define WP_W4_CE_COUNT GTA4L_WIFI_CE_COUNT

enum wp_w4_phase {
	WP_W4_PH_IDLE = 0,
	WP_W4_PH_WAIT_READY,
	WP_W4_PH_CONNECT_HTT,
	WP_W4_PH_CONNECT_WMI,
	WP_W4_PH_WAIT_SERVICE_READY,
	WP_W4_PH_WAIT_WMI_READY,
	WP_W4_PH_HTT_VERSION,
	WP_W4_PH_WMI_COMMANDS,
	WP_W4_PH_SCAN_DELAY,
	WP_W4_PH_SCAN_RUN,
	WP_W4_PH_DONE,
	WP_W4_PH_FAILED
};

struct wp_w4_ring {
	uint32_t n;
	uint32_t mask;
	uint32_t sw;
	uint32_t write;
	uint32_t hw;
	uint8_t *desc;
	uint32_t desc_iova;
	uint8_t *buf;
	uint32_t buf_iova;
};

struct wp_w4_ep {
	uint16_t service;
	uint16_t max_len;
	uint8_t ul;
	uint8_t dl;
	uint8_t flow;
	uint8_t seq;
	uint32_t rx;
	uint32_t tx;
};

struct wp_w4_state {
	struct wp_w3_state *w3;
	uint8_t started;
	uint8_t failed;
	uint8_t done;
	uint8_t phase;
	uint8_t smmu_active;
	uint8_t ce_up;
	uint8_t wmi_init_built;
	uint8_t htc_ready;
	uint8_t svc_rdy_seen;
	uint8_t svc_avail_seen;
	uint8_t rdy_seen;
	uint8_t htt_version;
	uint8_t htt_major;
	uint8_t htt_minor;
	uint8_t rx_full_reorder;
	uint8_t ack_rssi;
	uint8_t extend_address;
	uint8_t mac[6];
	uint64_t started_ms;
	uint64_t phase_started_ms;
	uint64_t summary_ms;
	uint64_t wmi_wait_ms;
	/* SMMU and the bounded DMA pool. */
	uint8_t *smmu;
	uint32_t gr1_offset;
	uint32_t cb_base;
	uint32_t smr_index;
	uint32_t cb_index;
	uint32_t orig_smr;
	uint32_t orig_s2cr;
	uint32_t orig_cbar;
	uint32_t orig_cba2r;
	uint8_t *tables_alloc;
	uint64_t tables_pa;
	struct gta4l_wifi_smmu_tables *tables;
	uint8_t *pool_alloc;
	uint64_t pool_pa;
	uint8_t *pool;
	uint32_t used;
	/* Copy engines. */
	uint8_t *regs;
	uint8_t *shadow;
	uint32_t rri_iova;
	volatile uint32_t *rri;
	struct wp_w4_ring src[WP_W4_CE_COUNT];
	struct wp_w4_ring dst[WP_W4_CE_COUNT];
	uint32_t ce_rx[WP_W4_CE_COUNT];
	uint32_t ce_tx[WP_W4_CE_COUNT];
	uint32_t ce_done[WP_W4_CE_COUNT];
	uint32_t ce_bad;
	uint32_t ce_polls;
	/* HTC. */
	struct wp_w4_ep ep[WP_W4_EP_COUNT];
	int32_t credits[WP_W4_EP_COUNT];
	uint8_t ctl_buf[256];
	uint32_t ctl_len;
	uint8_t ctl_new;
	uint8_t svc_rdy[2048];
	uint32_t svc_rdy_len;
	uint8_t svc_avail[256];
	uint32_t svc_avail_len;
	uint8_t rdy[512];
	uint32_t rdy_len;
	uint16_t credit_count;
	uint16_t credit_size;
	uint16_t alt_credit_size;
	uint8_t max_eps;
	uint8_t bundle;
	int32_t total_credits;
	int htc_htt;
	int htc_wmi;
	uint32_t wmi_events;
	uint32_t htt_messages;
	uint32_t log_messages;
	uint32_t unsolicited;
	uint32_t dropped;
	uint32_t wmi_last;
	uint32_t wmi_last_len;
	uint32_t wmi_ids[WP_W4_WMI_EVENT_SLOTS];
	uint32_t wmi_counts[WP_W4_WMI_EVENT_SLOTS];
	/* WMI host memory, commands and HTT RX ring. */
	struct gta4l_wifi_wmi_mem_chunk chunks[GTA4L_WIFI_WMI_MAX_CHUNKS];
	uint32_t chunk_count;
	uint32_t wmi_init_len;
	uint32_t wmi_step;
	uint8_t wmi_tx[WP_W4_WMI_TX_BYTES];
	uint8_t htc_tx[GTA4L_WIFI_HTC_MAX_TX_BYTES];
	uint8_t *htt_ring;
	uint32_t htt_ring_iova;
	uint8_t *htt_index;
	uint32_t htt_index_iova;
	uint8_t *htt_buffers;
	uint32_t htt_buffers_iova;
	uint8_t *htt_frag;
	uint32_t htt_frag_iova;
	uint32_t htt_types[32];
	/* Scan and received-frame counters (no SSID/BSSID/MAC logging). */
	uint32_t scan_number;
	uint32_t scan_started;
	uint32_t scan_completed;
	uint32_t scan_reason;
	uint32_t scan_events;
	uint32_t scan_channels;
	uint32_t scan_last_type;
	uint32_t scan_last_mhz;
	uint32_t scan_bad;
	uint32_t mgmt_frames;
	uint32_t beacons;
	uint32_t band2;
	uint32_t band5;
	uint32_t best_snr;
	uint32_t bss_count;
	uint32_t bss_hash[WP_W4_BSS_SLOTS];
	uint32_t chan_infos;
	int32_t noise_low;
	int32_t noise_high;
	uint32_t busy_most;
	uint32_t wmi_errors;
	uint32_t htc_errors;
};

static struct wp_w4_state wp_w4;
static int wp_w4_enable;

static uint64_t
wp_w4_now_ms(void)
{
	return wp_w3_now_ms();
}

static inline uint32_t
wp_w4_ce_read(struct wp_w4_state *w4, unsigned int id, uint32_t reg)
{
	return wp_read32((uintptr_t)w4->regs,
	    id * GTA4L_WIFI_CE_STRIDE + reg);
}

static inline void
wp_w4_ce_write(struct wp_w4_state *w4, unsigned int id, uint32_t reg,
    uint32_t value)
{
	wp_write32((uintptr_t)w4->regs,
	    id * GTA4L_WIFI_CE_STRIDE + reg, value);
}

static uint32_t
wp_w4_ce_src_read(struct wp_w4_state *w4, unsigned int id)
{
	const struct gta4l_wifi_ce_host_cfg *cfg =
	    &gta4l_wifi_ce_host_cfg[id];

	if ((cfg->flags & GTA4L_WIFI_CE_ATTR_DIS_INTR) != 0u) {
		return w4->rri[id] & 0xffffu;
	}
	return wp_w4_ce_read(w4, id, GTA4L_WIFI_CE_REG_SRC_READ);
}

static uint32_t
wp_w4_ce_dst_read(struct wp_w4_state *w4, unsigned int id)
{
	const struct gta4l_wifi_ce_host_cfg *cfg =
	    &gta4l_wifi_ce_host_cfg[id];

	if ((cfg->flags & GTA4L_WIFI_CE_ATTR_DIS_INTR) != 0u) {
		return (w4->rri[id] >> 16) & 0xffffu;
	}
	return wp_w4_ce_read(w4, id, GTA4L_WIFI_CE_REG_DST_READ);
}

static uint32_t
wp_w4_ce_shadow_offset(unsigned int id)
{
	switch (id) {
	case 0u:
		return GTA4L_WIFI_CE_SHADOW_SEND_0;
	case 3u:
		return GTA4L_WIFI_CE_SHADOW_SEND_3;
	case 4u:
		return GTA4L_WIFI_CE_SHADOW_SEND_4;
	case 5u:
		return GTA4L_WIFI_CE_SHADOW_SEND_5;
	case 7u:
		return GTA4L_WIFI_CE_SHADOW_SEND_7;
	default:
		return 0xffffffffu;
	}
}

static void
wp_w4_ce_rx_post(struct wp_w4_state *w4, unsigned int id)
{
	const struct gta4l_wifi_ce_host_cfg *cfg =
	    &gta4l_wifi_ce_host_cfg[id];
	struct wp_w4_ring *d = &w4->dst[id];
	uint32_t free_slots;
	uint8_t desc[GTA4L_WIFI_CE_DESC_BYTES];

	if (d->n == 0u || d->buf == NULL) {
		return;
	}
	free_slots = ((d->sw - 1u) - d->write) & d->mask;
	while (free_slots != 0u) {
		uint32_t address = d->buf_iova +
		    d->write * cfg->src_max;

		gta4l_wifi_ce_desc_build(desc, address, 0u, 0u, 0);
		memcpy(d->desc + (size_t)d->write *
		    GTA4L_WIFI_CE_DESC_BYTES, desc,
		    GTA4L_WIFI_CE_DESC_BYTES);
		d->write = (d->write + 1u) & d->mask;
		wp_dsb();
		wp_w4_ce_write(w4, id, GTA4L_WIFI_CE_REG_DST_WRITE,
		    d->write);
		free_slots--;
	}
}

static int
wp_w4_ce_send(struct wp_w4_state *w4, unsigned int id,
    const uint8_t *data, uint32_t bytes, uint32_t transfer_id)
{
	const struct gta4l_wifi_ce_host_cfg *cfg;
	struct wp_w4_ring *s;
	uint32_t sw;
	uint32_t shadow;
	uint32_t address;
	uint8_t desc[GTA4L_WIFI_CE_DESC_BYTES];

	if (id >= WP_W4_CE_COUNT || !w4->ce_up || data == NULL) {
		return -1;
	}
	cfg = &gta4l_wifi_ce_host_cfg[id];
	s = &w4->src[id];
	if (s->n == 0u || s->buf == NULL || bytes > cfg->src_max) {
		return -1;
	}
	sw = w4->rri[id] & 0xffffu;
	if ((((sw - 1u) - s->write) & s->mask) == 0u) {
		return -2;
	}
	shadow = wp_w4_ce_shadow_offset(id);
	if (shadow == 0xffffffffu) {
		return -1;
	}
	address = s->buf_iova + s->write * cfg->src_max;
	memcpy(s->buf + (size_t)s->write * cfg->src_max, data, bytes);
	gta4l_wifi_ce_desc_build(desc, address, (uint16_t)bytes,
	    (uint16_t)((transfer_id << 4) & 0xfff0u), 0);
	memcpy(s->desc + (size_t)s->write * GTA4L_WIFI_CE_DESC_BYTES,
	    desc, GTA4L_WIFI_CE_DESC_BYTES);
	s->write = (s->write + 1u) & s->mask;
	wp_dsb();
	wp_write32((uintptr_t)w4->shadow, shadow, s->write);
	w4->ce_tx[id]++;
	return 0;
}

static uint8_t *
wp_w4_alloc(struct wp_w4_state *w4, uint32_t bytes, uint32_t *iova)
{
	uint32_t at = (w4->used + 63u) & ~63u;

	if (bytes == 0u || at > GTA4L_WIFI_SMMU_DMA_MAX_BYTES ||
	    bytes > GTA4L_WIFI_SMMU_DMA_MAX_BYTES - at) {
		return NULL;
	}
	w4->used = at + bytes;
	if (iova != NULL) {
		*iova = GTA4L_WIFI_SMMU_IOVA_BASE + at;
	}
	return w4->pool + at;
}

static void
wp_w4_htc_rx(struct wp_w4_state *w4, unsigned int pipe,
    const uint8_t *data, uint32_t bytes);

static void
wp_w4_ce_service(struct wp_w4_state *w4, unsigned int id)
{
	const struct gta4l_wifi_ce_host_cfg *cfg =
	    &gta4l_wifi_ce_host_cfg[id];
	struct wp_w4_ring *d = &w4->dst[id];
	struct wp_w4_ring *s = &w4->src[id];

	wp_w4_ce_write(w4, id, GTA4L_WIFI_CE_REG_STATUS, 0x1fu);
	if ((cfg->callback & 2u) != 0u) {
		for (;;) {
			uint8_t *desc = d->desc + (size_t)d->sw *
			    GTA4L_WIFI_CE_DESC_BYTES;
			uint16_t length;
			const uint8_t *payload;

			memcpy(&length, desc + 8u, 2u);
			if (length == 0u) {
				break;
			}
			desc[8] = 0u;
			desc[9] = 0u;
			payload = d->buf + (size_t)d->sw * cfg->src_max;
			d->sw = (d->sw + 1u) & d->mask;
			w4->ce_rx[id]++;
			if (length > cfg->src_max) {
				w4->ce_bad++;
				continue;
			}
			wp_w4_htc_rx(w4, id, payload, length);
		}
		wp_w4_ce_rx_post(w4, id);
	}
	if ((cfg->callback & 1u) != 0u) {
		for (;;) {
			if (s->hw == s->sw) {
				uint32_t current =
				    wp_w4_ce_src_read(w4, id);

				if (current == 0xffffffffu) {
					break;
				}
				s->hw = current & s->mask;
			}
			if ((wp_w4_ce_src_read(w4, id) & s->mask) ==
			    s->sw) {
				break;
			}
			s->desc[16u * s->sw + 8u] = 0u;
			s->desc[16u * s->sw + 9u] = 0u;
			s->sw = (s->sw + 1u) & s->mask;
			w4->ce_done[id]++;
		}
	}
}

static void
wp_w4_ce_poll(struct wp_w4_state *w4)
{
	unsigned int id;

	if (w4->ce_up == 0u) {
		return;
	}
	w4->ce_polls++;
	for (id = 0u; id < WP_W4_CE_COUNT; id++) {
		wp_w4_ce_service(w4, id);
	}
}

static int
wp_w4_ce_power_up(struct wp_w4_state *w4)
{
	unsigned int id;

	w4->regs = (uint8_t *)(uintptr_t)ml_io_map(WP_W4_CE_MAP_BASE,
	    WP_W4_CE_MAP_BYTES);
	if (w4->regs == NULL) {
		GTA4L_WIFI_LOG("w4 ce-map regs=0");
		return -2;
	}
	w4->shadow = (uint8_t *)(uintptr_t)ml_io_map(
	    WP_W4_SHADOW_MAP_BASE, WP_W4_SHADOW_MAP_BYTES);
	if (w4->shadow == NULL) {
		GTA4L_WIFI_LOG("w4 ce-map shadow=0");
		return -2;
	}
	w4->pool = (uint8_t *)(uintptr_t)ml_io_map_unmappable(
	    (vm_offset_t)w4->pool_pa, GTA4L_WIFI_SMMU_DMA_MAX_BYTES,
	    WP_W4_POOL_FLAGS);
	if (w4->pool == NULL) {
		GTA4L_WIFI_LOG("w4 ce-map pool=0");
		return -2;
	}
	w4->used = 0u;
	memset(w4->pool, 0, GTA4L_WIFI_SMMU_DMA_MAX_BYTES);
	wp_dsb();
	w4->rri = (volatile uint32_t *)(void *)wp_w4_alloc(w4,
	    WP_W4_CE_COUNT * 4u, &w4->rri_iova);
	if (w4->rri == NULL) {
		return -3;
	}
	for (id = 0u; id < WP_W4_CE_COUNT; id++) {
		const struct gta4l_wifi_ce_host_cfg *cfg =
		    &gta4l_wifi_ce_host_cfg[id];
		struct wp_w4_ring *s = &w4->src[id];
		struct wp_w4_ring *d = &w4->dst[id];

		memset(s, 0, sizeof(*s));
		memset(d, 0, sizeof(*d));
		if (cfg->src_n != 0u) {
			s->n = cfg->src_n;
			s->desc = wp_w4_alloc(w4,
			    GTA4L_WIFI_CE_DESC_BYTES * s->n,
			    &s->desc_iova);
			if ((cfg->callback & 1u) != 0u) {
				s->buf = wp_w4_alloc(w4,
				    s->n * cfg->src_max, &s->buf_iova);
			}
		}
		if (cfg->dst_n != 0u) {
			d->n = cfg->dst_n;
			d->desc = wp_w4_alloc(w4,
			    GTA4L_WIFI_CE_DESC_BYTES * d->n,
			    &d->desc_iova);
			if (cfg->src_max != 0u) {
				d->buf = wp_w4_alloc(w4,
				    d->n * cfg->src_max, &d->buf_iova);
			}
		}
		if ((s->n != 0u && s->desc == NULL) ||
		    (d->n != 0u && (d->desc == NULL ||
		    (cfg->src_max != 0u && d->buf == NULL))) ||
		    (s->n != 0u && (cfg->callback & 1u) != 0u &&
		    s->buf == NULL)) {
			GTA4L_WIFI_LOG("w4 ce-alloc fail id=%u used=%u",
			    id, w4->used);
			return -3;
		}
		s->mask = s->n != 0u ? s->n - 1u : 0u;
		d->mask = d->n != 0u ? d->n - 1u : 0u;
	}
	wp_dsb();
	wp_write32((uintptr_t)w4->regs,
	    WP_W4_CE_WRAPPER_OFFSET + GTA4L_WIFI_CE_WRAPPER_RRI_LOW,
	    w4->rri_iova);
	wp_write32((uintptr_t)w4->regs,
	    WP_W4_CE_WRAPPER_OFFSET + GTA4L_WIFI_CE_WRAPPER_RRI_HIGH, 0u);
	for (id = 0u; id < WP_W4_CE_COUNT; id++) {
		uint32_t ctrl1 = wp_w4_ce_read(w4, id,
		    GTA4L_WIFI_CE_REG_CTRL1);

		wp_w4_ce_write(w4, id, GTA4L_WIFI_CE_REG_CTRL1,
		    ctrl1 | GTA4L_WIFI_CE_CTRL1_RESET);
	}
	for (id = 0u; id < WP_W4_CE_COUNT; id++) {
		const struct gta4l_wifi_ce_host_cfg *cfg =
		    &gta4l_wifi_ce_host_cfg[id];
		struct wp_w4_ring *s = &w4->src[id];
		struct wp_w4_ring *d = &w4->dst[id];

		if (s->n != 0u) {
			uint32_t ctrl1;

			s->sw = wp_w4_ce_src_read(w4, id) & s->mask;
			s->hw = s->sw;
			s->write = wp_w4_ce_read(w4, id,
			    GTA4L_WIFI_CE_REG_SRC_WRITE) & s->mask;
			wp_w4_ce_write(w4, id,
			    GTA4L_WIFI_CE_REG_SRC_BASE_LOW, s->desc_iova);
			wp_w4_ce_write(w4, id,
			    GTA4L_WIFI_CE_REG_SRC_BASE_HIGH, 0u);
			wp_w4_ce_write(w4, id,
			    GTA4L_WIFI_CE_REG_SRC_SIZE, s->n);
			ctrl1 = wp_w4_ce_read(w4, id,
			    GTA4L_WIFI_CE_REG_CTRL1);
			wp_w4_ce_write(w4, id,
			    GTA4L_WIFI_CE_REG_CTRL1,
			    (ctrl1 & ~0xffffu) |
			    (cfg->src_max & 0xffffu));
			ctrl1 = wp_w4_ce_read(w4, id,
			    GTA4L_WIFI_CE_REG_CTRL1);
			wp_w4_ce_write(w4, id,
			    GTA4L_WIFI_CE_REG_CTRL1,
			    ctrl1 & ~GTA4L_WIFI_CE_CTRL1_SRC_RING);
			ctrl1 = wp_w4_ce_read(w4, id,
			    GTA4L_WIFI_CE_REG_SRC_WM);
			wp_w4_ce_write(w4, id,
			    GTA4L_WIFI_CE_REG_SRC_WM,
			    ctrl1 & ~0xffff0000u);
			ctrl1 = wp_w4_ce_read(w4, id,
			    GTA4L_WIFI_CE_REG_SRC_WM);
			wp_w4_ce_write(w4, id,
			    GTA4L_WIFI_CE_REG_SRC_WM,
			    (ctrl1 & ~0xffffu) | (s->n & 0xffffu));
		}
		if (d->n != 0u) {
			uint32_t ctrl1;

			d->sw = wp_w4_ce_dst_read(w4, id) & d->mask;
			d->write = wp_w4_ce_read(w4, id,
			    GTA4L_WIFI_CE_REG_DST_WRITE) & d->mask;
			wp_w4_ce_write(w4, id,
			    GTA4L_WIFI_CE_REG_DST_BASE_LOW, d->desc_iova);
			ctrl1 = wp_w4_ce_read(w4, id,
			    GTA4L_WIFI_CE_REG_DST_BASE_HIGH);
			wp_w4_ce_write(w4, id,
			    GTA4L_WIFI_CE_REG_DST_BASE_HIGH, ctrl1 & ~0x1fu);
			wp_w4_ce_write(w4, id,
			    GTA4L_WIFI_CE_REG_DST_SIZE, d->n);
			ctrl1 = wp_w4_ce_read(w4, id,
			    GTA4L_WIFI_CE_REG_CTRL1);
			wp_w4_ce_write(w4, id,
			    GTA4L_WIFI_CE_REG_CTRL1,
			    ctrl1 & ~GTA4L_WIFI_CE_CTRL1_DST_RING);
			ctrl1 = wp_w4_ce_read(w4, id,
			    GTA4L_WIFI_CE_REG_DST_WM);
			wp_w4_ce_write(w4, id,
			    GTA4L_WIFI_CE_REG_DST_WM,
			    ctrl1 & ~0xffff0000u);
			ctrl1 = wp_w4_ce_read(w4, id,
			    GTA4L_WIFI_CE_REG_DST_WM);
			wp_w4_ce_write(w4, id,
			    GTA4L_WIFI_CE_REG_DST_WM,
			    (ctrl1 & ~0xffffu) | (d->n & 0xffffu));
		}
	}
	for (id = 0u; id < WP_W4_CE_COUNT; id++) {
		uint32_t ie = wp_w4_ce_read(w4, id,
		    GTA4L_WIFI_CE_REG_HOST_IE);
		uint32_t misc = wp_w4_ce_read(w4, id,
		    GTA4L_WIFI_CE_REG_MISC_IE);

		wp_w4_ce_write(w4, id, GTA4L_WIFI_CE_REG_HOST_IE,
		    ie & ~0x1fu);
		wp_w4_ce_write(w4, id, GTA4L_WIFI_CE_REG_MISC_IE,
		    misc & ~0x3e0u);
	}
	wp_dsb();
	w4->ce_up = 1u;
	GTA4L_WIFI_LOG("w4 ce up used=%u/%u rri=0x%x poll=1",
	    w4->used, GTA4L_WIFI_SMMU_DMA_MAX_BYTES, w4->rri_iova);
	return 0;
}

static void
wp_w4_ce_start(struct wp_w4_state *w4)
{
	unsigned int id;

	for (id = 0u; id < WP_W4_CE_COUNT; id++) {
		wp_w4_ce_rx_post(w4, id);
	}
}

static void
wp_w4_htc_init(struct wp_w4_state *w4)
{
	unsigned int e;
	uint8_t ul = 0u;
	uint8_t dl = 0u;

	memset(w4->ep, 0, sizeof(w4->ep));
	memset(w4->credits, 0, sizeof(w4->credits));
	memset(w4->ctl_buf, 0, sizeof(w4->ctl_buf));
	w4->ctl_len = 0u;
	w4->ctl_new = 0u;
	w4->htc_htt = -1;
	w4->htc_wmi = -1;
	for (e = 0u; e < WP_W4_EP_COUNT; e++) {
		w4->ep[e].flow = 1u;
	}
	w4->ep[0].service = GTA4L_WIFI_HTC_SERVICE_CONTROL;
	w4->ep[0].max_len = 256u;
	w4->ep[0].flow = 0u;
	if (gta4l_wifi_htc_service_map(GTA4L_WIFI_HTC_SERVICE_CONTROL,
	    &ul, &dl) == GTA4L_WIFI_OK) {
		w4->ep[0].ul = ul;
		w4->ep[0].dl = dl;
	}
}

static int
wp_w4_htc_send(struct wp_w4_state *w4, uint8_t eid,
    const uint8_t *payload, uint32_t bytes)
{
	uint8_t flags = 0u;
	size_t length;
	int sent;

	if (eid >= WP_W4_EP_COUNT || bytes + GTA4L_WIFI_HTC_HEADER_BYTES >
	    GTA4L_WIFI_HTC_MAX_TX_BYTES || w4->ep[eid].service == 0u) {
		return -1;
	}
	if (w4->ep[eid].flow != 0u) {
		int32_t need;

		if (w4->credit_size == 0u) {
			return -3;
		}
		need = (int32_t)((bytes + GTA4L_WIFI_HTC_HEADER_BYTES +
		    w4->credit_size - 1u) / w4->credit_size);
		if (w4->credits[eid] < need) {
			return -2;
		}
		w4->credits[eid] -= need;
		flags = GTA4L_WIFI_HTC_FLAG_NEED_CREDIT_UPDATE;
	}
	length = gta4l_wifi_htc_build_send(w4->htc_tx, sizeof(w4->htc_tx),
	    eid, flags, w4->ep[eid].seq++, payload, bytes);
	if (length == 0u) {
		return -1;
	}
	sent = wp_w4_ce_send(w4, w4->ep[eid].ul, w4->htc_tx,
	    (uint32_t)length, eid);
	if (sent == 0) {
		w4->ep[eid].tx++;
	}
	return sent;
}

static void
wp_w4_smmu_report_faults(struct wp_w4_state *w4, uint32_t *gfsr,
    uint32_t *gfsynr0, uint32_t *fsr, uint64_t *far, uint32_t *fsynr)
{
	uintptr_t smmu = (uintptr_t)w4->smmu;

	*gfsr = 0u;
	*gfsynr0 = 0u;
	*fsr = 0u;
	*far = 0u;
	*fsynr = 0u;
	if (smmu == 0u) {
		return;
	}
	*gfsr = wp_read32(smmu, GTA4L_WIFI_SMMU_REG_GFSR);
	*gfsynr0 = wp_read32(smmu, GTA4L_WIFI_SMMU_REG_GFSYNR0);
	if (w4->cb_base != 0u) {
		*fsr = wp_read32(smmu, w4->cb_base +
		    GTA4L_WIFI_SMMU_CB_FSR);
		*far = wp_read64(smmu, w4->cb_base +
		    GTA4L_WIFI_SMMU_CB_FAR);
		*fsynr = wp_read32(smmu, w4->cb_base +
		    GTA4L_WIFI_SMMU_CB_FSYNR0);
	}
}

static void
wp_w4_smmu_disable(struct wp_w4_state *w4)
{
	uintptr_t smmu = (uintptr_t)w4->smmu;

	if (smmu == 0u || w4->smmu_active == 0u) {
		return;
	}
	wp_write32(smmu, w4->cb_base + GTA4L_WIFI_SMMU_CB_SCTLR, 0u);
	wp_write32(smmu, w4->gr1_offset +
	    GTA4L_WIFI_SMMU_GR1_CBAR(w4->cb_index), w4->orig_cbar);
	wp_write32(smmu, w4->gr1_offset +
	    GTA4L_WIFI_SMMU_GR1_CBA2R(w4->cb_index), w4->orig_cba2r);
	wp_write32(smmu, GTA4L_WIFI_SMMU_REG_S2CR(w4->smr_index),
	    w4->orig_s2cr);
	wp_write32(smmu, GTA4L_WIFI_SMMU_REG_SMR(w4->smr_index),
	    w4->orig_smr);
	wp_write32(smmu, w4->cb_base + GTA4L_WIFI_SMMU_CB_S1_TLBIASID,
	    w4->cb_index);
	wp_write32(smmu, w4->cb_base + GTA4L_WIFI_SMMU_CB_TLBSYNC, 0u);
	wp_dsb();
	w4->smmu_active = 0u;
}

static int
wp_w4_smmu_setup(struct wp_w4_state *w4)
{
	struct gta4l_wifi_smmu_scan scan;
	struct gta4l_wifi_smmu_config config;
	uint64_t l3_pa[GTA4L_WIFI_SMMU_L3_PAGES];
	uintptr_t smmu;
	uint32_t scr0;
	uint32_t id0;
	uint32_t id1;
	uint32_t id2;
	uint32_t gfsr;
	uint32_t gfsynr0;
	uint32_t cbar;
	uint32_t sctlr;
	uint32_t stale;
	uint32_t i;
	int status;

	w4->smmu = (uint8_t *)(uintptr_t)ml_io_map(GTA4L_WIFI_SMMU_BASE,
	    GTA4L_WIFI_SMMU_SIZE);
	if (w4->smmu == NULL) {
		GTA4L_WIFI_LOG("w4 smmu map=0");
		return 0;
	}
	smmu = (uintptr_t)w4->smmu;
	scr0 = wp_read32(smmu, GTA4L_WIFI_SMMU_REG_SCR0);
	id0 = wp_read32(smmu, GTA4L_WIFI_SMMU_REG_ID0);
	id1 = wp_read32(smmu, GTA4L_WIFI_SMMU_REG_ID1);
	id2 = wp_read32(smmu, GTA4L_WIFI_SMMU_REG_ID2);
	gfsr = wp_read32(smmu, GTA4L_WIFI_SMMU_REG_GFSR);
	gfsynr0 = wp_read32(smmu, GTA4L_WIFI_SMMU_REG_GFSYNR0);
	GTA4L_WIFI_LOG("w4 smmu hdr scr0=%08x id0=%08x id1=%08x "
	    "id2=%08x gfsr=%08x gfsynr0=%08x", scr0, id0, id1, id2,
	    gfsr, gfsynr0);
	status = gta4l_wifi_smmu_scan_init(&scan, scr0, id0, id1, id2);
	if (status != GTA4L_WIFI_OK || scan.layout_valid == 0u) {
		GTA4L_WIFI_LOG("w4 smmu layout fail status=%d valid=%u",
		    status, scan.layout_valid);
		return 0;
	}
	for (i = 0u; i < scan.nsmrg; i++) {
		uint32_t smr = wp_read32(smmu,
		    GTA4L_WIFI_SMMU_REG_SMR(i));
		uint32_t s2cr = wp_read32(smmu,
		    GTA4L_WIFI_SMMU_REG_S2CR(i));

		gta4l_wifi_smmu_scan_smr(&scan, i, smr, s2cr);
	}
	for (i = 0u; i < scan.numcb; i++) {
		uint32_t cb_base =
		    gta4l_wifi_smmu_scan_cb_base(&scan, i);
		uint32_t cb_cbar = wp_read32(smmu, scan.gr1_offset +
		    GTA4L_WIFI_SMMU_GR1_CBAR(i));
		uint32_t cb_cba2r = wp_read32(smmu, scan.gr1_offset +
		    GTA4L_WIFI_SMMU_GR1_CBA2R(i));
		uint32_t cb_sctlr = wp_read32(smmu, cb_base +
		    GTA4L_WIFI_SMMU_CB_SCTLR);

		gta4l_wifi_smmu_scan_cb(&scan, i, cb_cbar, cb_cba2r,
		    cb_sctlr);
	}
	gta4l_wifi_smmu_scan_finish(&scan);
	GTA4L_WIFI_LOG("w4 smmu scan valid=%u matches=%u free-smr=%d "
	    "free-cb=%d cbs=%u gr1=0x%x", scan.valid_smrs,
	    scan.matching_smrs, (int)scan.free_smr, (int)scan.free_cb,
	    scan.cb_scanned, scan.gr1_offset);
	if (scan.matching_smrs != 0u || scan.free_smr < 0 ||
	    scan.free_cb < 0) {
		return 0;
	}
	w4->gr1_offset = scan.gr1_offset;
	w4->smr_index = (uint32_t)scan.free_smr;
	w4->cb_index = (uint32_t)scan.free_cb;
	w4->cb_base = gta4l_wifi_smmu_scan_cb_base(&scan,
	    w4->cb_index);
	w4->orig_smr = wp_read32(smmu,
	    GTA4L_WIFI_SMMU_REG_SMR(w4->smr_index));
	w4->orig_s2cr = wp_read32(smmu,
	    GTA4L_WIFI_SMMU_REG_S2CR(w4->smr_index));
	w4->orig_cbar = wp_read32(smmu, w4->gr1_offset +
	    GTA4L_WIFI_SMMU_GR1_CBAR(w4->cb_index));
	w4->orig_cba2r = wp_read32(smmu, w4->gr1_offset +
	    GTA4L_WIFI_SMMU_GR1_CBA2R(w4->cb_index));
	w4->tables_alloc = IOMallocContiguous(WP_W4_TABLES_ALLOC,
	    4096u, &w4->tables_pa);
	if (w4->tables_alloc == NULL || w4->tables_pa == 0u ||
	    (w4->tables_pa & (GTA4L_WIFI_SMMU_PAGE_SIZE - 1u)) != 0u) {
		GTA4L_WIFI_LOG("w4 smmu tables-alloc=0");
		return 0;
	}
	w4->tables = (struct gta4l_wifi_smmu_tables *)(void *)
	    w4->tables_alloc;
	l3_pa[0] = w4->tables_pa + 2u * 4096u;
	l3_pa[1] = w4->tables_pa + 3u * 4096u;
	l3_pa[2] = w4->tables_pa + 4u * 4096u;
	l3_pa[3] = w4->tables_pa + 5u * 4096u;
	status = gta4l_wifi_smmu_init(w4->tables, w4->tables_pa,
	    w4->tables_pa + 4096u, l3_pa);
	if (status != GTA4L_WIFI_OK) {
		GTA4L_WIFI_LOG("w4 smmu tables-init=%d", status);
		return 0;
	}
	w4->pool_alloc = IOMallocContiguous(
	    GTA4L_WIFI_SMMU_DMA_MAX_BYTES, 4096u, &w4->pool_pa);
	if (w4->pool_alloc == NULL || w4->pool_pa == 0u ||
	    (w4->pool_pa & (GTA4L_WIFI_SMMU_PAGE_SIZE - 1u)) != 0u) {
		GTA4L_WIFI_LOG("w4 smmu pool-alloc=0");
		return 0;
	}
	status = gta4l_wifi_smmu_map(w4->tables,
	    GTA4L_WIFI_SMMU_IOVA_BASE, w4->pool_pa,
	    GTA4L_WIFI_SMMU_DMA_MAX_BYTES,
	    GTA4L_WIFI_SMMU_DEFAULT_ATTR);
	if (status != GTA4L_WIFI_OK) {
		GTA4L_WIFI_LOG("w4 smmu map=%d", status);
		return 0;
	}
	status = gta4l_wifi_smmu_config_build(&config, w4->smr_index,
	    w4->cb_index, w4->tables_pa);
	if (status != GTA4L_WIFI_OK) {
		GTA4L_WIFI_LOG("w4 smmu config=%d", status);
		return 0;
	}
	FlushPoC_DcacheRegion((vm_offset_t)(uintptr_t)w4->tables_alloc,
	    WP_W4_TABLE_FLUSH_BYTES);
	wp_dsb();
	/* Clear stale fault status on the borrowed CB/global block. */
	stale = wp_read32(smmu, GTA4L_WIFI_SMMU_REG_GFSR);
	if (stale != 0u) {
		wp_write32(smmu, GTA4L_WIFI_SMMU_REG_GFSR, stale);
	}
	stale = wp_read32(smmu, w4->cb_base + GTA4L_WIFI_SMMU_CB_FSR);
	if (stale != 0u) {
		wp_write32(smmu, w4->cb_base + GTA4L_WIFI_SMMU_CB_FSR, stale);
	}
	wp_write32(smmu, w4->cb_base + GTA4L_WIFI_SMMU_CB_SCTLR, 0u);
	wp_write32(smmu, w4->gr1_offset +
	    GTA4L_WIFI_SMMU_GR1_CBA2R(w4->cb_index), config.cba2r);
	wp_write32(smmu, w4->gr1_offset +
	    GTA4L_WIFI_SMMU_GR1_CBAR(w4->cb_index), config.cbar);
	wp_write32(smmu, w4->cb_base + GTA4L_WIFI_SMMU_CB_TCR2,
	    config.tcr2);
	wp_write32(smmu, w4->cb_base + GTA4L_WIFI_SMMU_CB_TCR,
	    config.tcr);
	wp_write32(smmu, w4->cb_base + GTA4L_WIFI_SMMU_CB_TTBR0,
	    (uint32_t)config.ttbr0);
	wp_write32(smmu, w4->cb_base + GTA4L_WIFI_SMMU_CB_TTBR0 + 4u,
	    (uint32_t)(config.ttbr0 >> 32));
	wp_write32(smmu, w4->cb_base + GTA4L_WIFI_SMMU_CB_TTBR1, 0u);
	wp_write32(smmu, w4->cb_base + GTA4L_WIFI_SMMU_CB_TTBR1 + 4u,
	    0u);
	wp_write32(smmu, w4->cb_base + GTA4L_WIFI_SMMU_CB_MAIR0,
	    config.mair0);
	wp_write32(smmu, w4->cb_base + GTA4L_WIFI_SMMU_CB_MAIR1,
	    config.mair1);
	wp_write32(smmu, GTA4L_WIFI_SMMU_REG_S2CR(w4->smr_index),
	    config.s2cr);
	wp_write32(smmu, GTA4L_WIFI_SMMU_REG_SMR(w4->smr_index),
	    config.smr);
	wp_write32(smmu, w4->cb_base + GTA4L_WIFI_SMMU_CB_SCTLR,
	    config.sctlr);
	wp_dsb();
	wp_write32(smmu, w4->cb_base +
	    GTA4L_WIFI_SMMU_CB_S1_TLBIASID, w4->cb_index);
	wp_write32(smmu, w4->cb_base + GTA4L_WIFI_SMMU_CB_TLBSYNC, 0u);
	for (i = 0u; i < 1000u; i++) {
		if ((wp_read32(smmu, w4->cb_base +
		    GTA4L_WIFI_SMMU_CB_TLBSTATUS) & 1u) == 0u) {
			break;
		}
	}
	cbar = wp_read32(smmu, w4->gr1_offset +
	    GTA4L_WIFI_SMMU_GR1_CBAR(w4->cb_index));
	sctlr = wp_read32(smmu, w4->cb_base +
	    GTA4L_WIFI_SMMU_CB_SCTLR);
	if (cbar != config.cbar || sctlr != config.sctlr ||
	    wp_read32(smmu, GTA4L_WIFI_SMMU_REG_SMR(w4->smr_index)) !=
	    config.smr ||
	    wp_read32(smmu, GTA4L_WIFI_SMMU_REG_S2CR(w4->smr_index)) !=
	    config.s2cr) {
		GTA4L_WIFI_LOG("w4 smmu readback fail cbar=%08x sctlr=%08x "
		    "smr=%08x s2cr=%08x", cbar, sctlr,
		    wp_read32(smmu,
		    GTA4L_WIFI_SMMU_REG_SMR(w4->smr_index)),
		    wp_read32(smmu,
		    GTA4L_WIFI_SMMU_REG_S2CR(w4->smr_index)));
		return 0;
	}
	w4->smmu_active = 1u;
	GTA4L_WIFI_LOG("w4 smmu prog smr=%u cb=%u cbar=%08x cba2r=%08x "
	    "tcr=%08x tcr2=%08x ttbr0=%08x%08x smr=%08x s2cr=%08x "
	    "sctlr=%08x pool=0x%llx/%x tlb=%u",
	    w4->smr_index, w4->cb_index, config.cbar, config.cba2r,
	    config.tcr, config.tcr2,
	    (uint32_t)(config.ttbr0 >> 32),
	    (uint32_t)config.ttbr0, config.smr, config.s2cr,
	    config.sctlr, (unsigned long long)w4->pool_pa,
	    GTA4L_WIFI_SMMU_DMA_MAX_BYTES, i);
	return 1;
}

static void
wp_w4_wmi_note_event(struct wp_w4_state *w4, uint32_t id)
{
	unsigned int i;

	for (i = 0u; i < WP_W4_WMI_EVENT_SLOTS; i++) {
		if (w4->wmi_ids[i] == 0u || w4->wmi_ids[i] == id) {
			w4->wmi_ids[i] = id;
			w4->wmi_counts[i]++;
			break;
		}
	}
}

static void
wp_w4_scan_event(struct wp_w4_state *w4, const uint8_t *data,
    uint32_t length)
{
	struct gta4l_wifi_wmi_scan_event event;

	if (gta4l_wifi_wmi_parse_scan_event(data, length, &event) !=
	    GTA4L_WIFI_OK) {
		w4->scan_bad++;
		return;
	}
	w4->scan_events++;
	w4->scan_last_type = event.type;
	if (event.type == 1u) {
		w4->scan_started = 1u;
	}
	if (event.type == 8u) {
		w4->scan_channels++;
		w4->scan_last_mhz = event.mhz;
	}
	if (event.type == 2u || event.type == 0x40u) {
		w4->scan_completed = 1u;
		w4->scan_reason = event.reason;
	}
}

static void
wp_w4_chan_info(struct wp_w4_state *w4, const uint8_t *data,
    uint32_t length)
{
	struct gta4l_wifi_wmi_chan_info info;

	if (gta4l_wifi_wmi_parse_chan_info(data, length, &info) !=
	    GTA4L_WIFI_OK) {
		w4->scan_bad++;
		return;
	}
	if (w4->chan_infos == 0u || info.noise < w4->noise_low) {
		w4->noise_low = info.noise;
	}
	if (w4->chan_infos == 0u || info.noise > w4->noise_high) {
		w4->noise_high = info.noise;
	}
	if (info.cycles != 0u) {
		uint32_t busy = (uint32_t)((uint64_t)info.clear * 100u /
		    info.cycles);

		if (busy > w4->busy_most) {
			w4->busy_most = busy;
		}
	}
	w4->chan_infos++;
}

static void
wp_w4_mgmt_rx(struct wp_w4_state *w4, const uint8_t *data,
    uint32_t length)
{
	struct gta4l_wifi_wmi_mgmt_rx info;
	uint32_t hash;
	unsigned int i;

	if (gta4l_wifi_wmi_parse_mgmt_rx(data, length, &info) !=
	    GTA4L_WIFI_OK) {
		w4->scan_bad++;
		return;
	}
	w4->mgmt_frames++;
	if (info.frame_type != 0x80u && info.frame_type != 0x50u) {
		return;
	}
	w4->beacons++;
	if (info.channel <= 14u) {
		w4->band2++;
	} else {
		w4->band5++;
	}
	if (info.snr > w4->best_snr) {
		w4->best_snr = info.snr;
	}
	if (info.status != 0u || info.bssid == NULL) {
		return;
	}
	hash = 2166136261u;
	for (i = 0u; i < 6u; i++) {
		hash = (hash ^ info.bssid[i]) * 16777619u;
	}
	for (i = 0u; i < w4->bss_count && i < WP_W4_BSS_SLOTS; i++) {
		if (w4->bss_hash[i] == hash) {
			return;
		}
	}
	if (w4->bss_count < WP_W4_BSS_SLOTS) {
		w4->bss_hash[w4->bss_count] = hash;
	}
	w4->bss_count++;
}

static void
wp_w4_htc_rx(struct wp_w4_state *w4, unsigned int pipe,
    const uint8_t *data, uint32_t bytes)
{
	struct gta4l_wifi_htc_rx_info rx;
	uint32_t event_id = 0u;
	const uint8_t *event = NULL;
	uint32_t event_length = 0u;
	int status;

	(void)pipe;
	status = gta4l_wifi_htc_parse_rx(data, bytes, WP_W4_EP_COUNT,
	    w4->credits, &rx);
	if (status != GTA4L_WIFI_OK) {
		w4->dropped++;
		return;
	}
	w4->ep[rx.endpoint].rx++;
	if (rx.endpoint == 0u) {
		uint16_t id = rx.payload_length >= 2u ?
		    (uint16_t)(rx.payload[0] | (rx.payload[1] << 8)) : 0u;

		if (id == GTA4L_WIFI_HTC_MSG_READY ||
		    id == GTA4L_WIFI_HTC_MSG_CONNECT_SERVICE_RESP) {
			uint32_t copy = rx.payload_length <
			    sizeof(w4->ctl_buf) ? rx.payload_length :
			    (uint32_t)sizeof(w4->ctl_buf);
			memcpy(w4->ctl_buf, rx.payload, copy);
			w4->ctl_len = copy;
			w4->ctl_new = 1u;
		} else {
			w4->unsolicited++;
		}
		return;
	}
	if ((int)rx.endpoint == w4->htc_wmi) {
		if (gta4l_wifi_wmi_event_id(rx.payload, rx.payload_length,
		    &event_id, &event, &event_length) != GTA4L_WIFI_OK) {
			w4->wmi_errors++;
			return;
		}
		w4->wmi_last = event_id;
		w4->wmi_last_len = rx.payload_length;
		w4->wmi_events++;
		wp_w4_wmi_note_event(w4, event_id);
		if (event_id == GTA4L_WIFI_WMI_EVENT_SERVICE_READY &&
		    w4->svc_rdy_seen == 0u &&
		    event_length <= sizeof(w4->svc_rdy)) {
			memcpy(w4->svc_rdy, event, event_length);
			w4->svc_rdy_len = event_length;
			w4->svc_rdy_seen = 1u;
		} else if (event_id ==
		    GTA4L_WIFI_WMI_EVENT_SERVICE_AVAILABLE &&
		    w4->svc_avail_seen == 0u &&
		    event_length <= sizeof(w4->svc_avail)) {
			memcpy(w4->svc_avail, event, event_length);
			w4->svc_avail_len = event_length;
			w4->svc_avail_seen = 1u;
		} else if (event_id == GTA4L_WIFI_WMI_EVENT_READY &&
		    w4->rdy_seen == 0u &&
		    event_length <= sizeof(w4->rdy)) {
			memcpy(w4->rdy, event, event_length);
			w4->rdy_len = event_length;
			w4->rdy_seen = 1u;
		} else if (event_id == GTA4L_WIFI_WMI_EVENT_CHAN_INFO) {
			wp_w4_chan_info(w4, event, event_length);
		} else if (event_id == GTA4L_WIFI_WMI_EVENT_SCAN) {
			wp_w4_scan_event(w4, event, event_length);
		} else if (event_id == GTA4L_WIFI_WMI_EVENT_MGMT_RX) {
			wp_w4_mgmt_rx(w4, event, event_length);
		}
		return;
	}
	if ((int)rx.endpoint == w4->htc_htt) {
		w4->htt_messages++;
		if (rx.payload_length != 0u &&
		    rx.payload[0] < 32u) {
			w4->htt_types[rx.payload[0]]++;
		}
		if (rx.payload_length >= 1u &&
		    rx.payload[0] == GTA4L_WIFI_HTT_MSG_VERSION &&
		    gta4l_wifi_htt_parse_version(rx.payload,
		    rx.payload_length, &w4->htt_major,
		    &w4->htt_minor) == GTA4L_WIFI_OK) {
			w4->htt_version = 1u;
		}
		return;
	}
	if (rx.endpoint == 11u) {
		w4->log_messages++;
	}
}

static void
wp_w4_report(struct wp_w4_state *w4, int final, uint32_t reason_code,
    const char *reason)
{
	uint32_t gfsr;
	uint32_t gfsynr0;
	uint32_t fsr;
	uint64_t far;
	uint32_t fsynr;
	uint32_t ce_rx = 0u;
	uint32_t ce_tx = 0u;
	uint32_t ce_done = 0u;
	uint32_t i;
	uint64_t elapsed = wp_w4_now_ms() - w4->started_ms;
	int faults;
	int ok = 0;

	wp_w4_smmu_report_faults(w4, &gfsr, &gfsynr0, &fsr, &far,
	    &fsynr);
	faults = (gfsr & GTA4L_WIFI_SMMU_GFSR_USF) != 0u ||
	    (fsr & GTA4L_WIFI_SMMU_FSR_FAULT) != 0u;
	for (i = 0u; i < WP_W4_CE_COUNT; i++) {
		ce_rx += w4->ce_rx[i];
		ce_tx += w4->ce_tx[i];
		ce_done += w4->ce_done[i];
	}
	if (final != 0) {
		ok = w4->failed == 0u && w4->scan_completed != 0u &&
		    w4->band2 != 0u && w4->band5 != 0u && faults == 0 &&
		    w4->w3 != NULL && w4->w3->mpss_fatal == 0u;
	}
	GTA4L_WIFI_LOG("w4 %s t=%u ok=%d phase=%u reason=%s code=%u "
	    "completed=%u started=%u events=%u channels=%u last_type=0x%x "
	    "last_mhz=%u bad=%u",
	    final != 0 ? "final" : "sum", (unsigned)elapsed, ok,
	    w4->phase, reason != NULL ? reason : "-", reason_code,
	    w4->scan_completed, w4->scan_started, w4->scan_events,
	    w4->scan_channels, w4->scan_last_type, w4->scan_last_mhz,
	    w4->scan_bad);
	GTA4L_WIFI_LOG("w4 scan mgmt=%u beacons=%u bss=%u band2=%u "
	    "band5=%u best_snr=%u chaninfo=%u noise=%d..%d busy=%u%%",
	    w4->mgmt_frames, w4->beacons, w4->bss_count, w4->band2,
	    w4->band5, w4->best_snr, w4->chan_infos, w4->noise_low,
	    w4->noise_high, w4->busy_most);
	GTA4L_WIFI_LOG("w4 link ce rx=%u tx=%u done=%u bad=%u polls=%u "
	    "htc wmi_ev=%u htt_msg=%u drops=%u unsol=%u "
	    "smmu gfsr=%08x gfsynr0=%08x fsr=%08x far=%llx fsynr=%08x",
	    ce_rx, ce_tx, ce_done, w4->ce_bad, w4->ce_polls,
	    w4->wmi_events, w4->htt_messages, w4->dropped,
	    w4->unsolicited, gfsr, gfsynr0, fsr,
	    (unsigned long long)far, fsynr);
}

static void
wp_w4_fail(struct wp_w4_state *w4, const char *reason)
{
	uint32_t phase = w4->phase;

	if (w4->failed != 0u) {
		return;
	}
	GTA4L_WIFI_LOG("w4 fail phase=%u reason=%s t=%u", phase,
	    reason, (unsigned)(wp_w4_now_ms() - w4->started_ms));
	wp_w4_report(w4, 1, phase, reason);
	w4->failed = 1u;
	w4->phase = WP_W4_PH_FAILED;
	wp_w4_smmu_disable(w4);
}

static int
wp_w4_send_connect(struct wp_w4_state *w4, uint16_t service)
{
	uint8_t payload[8];
	size_t length;
	int sent;

	length = gta4l_wifi_htc_build_connect(payload, sizeof(payload),
	    service, (uint16_t)w4->total_credits);
	if (length == 0u) {
		return -1;
	}
	w4->ctl_new = 0u;
	sent = wp_w4_htc_send(w4, 0u, payload, (uint32_t)length);
	return sent;
}

static int
wp_w4_send_setup_complete(struct wp_w4_state *w4)
{
	uint8_t payload[12];
	size_t length;

	length = gta4l_wifi_htc_build_setup_complete(payload,
	    sizeof(payload));
	if (length == 0u) {
		return -1;
	}
	return wp_w4_htc_send(w4, 0u, payload, (uint32_t)length);
}

static int
wp_w4_prepare_service_ready(struct wp_w4_state *w4)
{
	struct gta4l_wifi_wmi_service_ready ready;
	unsigned int i;
	uint32_t iova = 0u;
	uint8_t *memory;
	uint64_t bytes64;
	int status;

	status = gta4l_wifi_wmi_parse_service_ready(w4->svc_rdy,
	    w4->svc_rdy_len, &ready);
	if (status != GTA4L_WIFI_OK) {
		GTA4L_WIFI_LOG("w4 wmi service-ready parse=%d len=%u",
		    status, w4->svc_rdy_len);
		return 0;
	}
	if (ready.abi_valid == 0u) {
		GTA4L_WIFI_LOG("w4 wmi service-ready abi mismatch "
		    "fw=0x%x abi=0x%x/%u", ready.fw_build,
		    ready.abi_version, ready.abi_minor);
		return 0;
	}
	w4->rx_full_reorder = ready.rx_full_reorder;
	if (w4->svc_avail_seen != 0u) {
		int ack = 0;
		int ext = 0;

		if (gta4l_wifi_wmi_parse_service_available(w4->svc_avail,
		    w4->svc_avail_len, &ack, &ext) == GTA4L_WIFI_OK) {
			w4->ack_rssi = (uint8_t)ack;
			w4->extend_address = (uint8_t)ext;
		}
	}
	w4->chunk_count = 0u;
	for (i = 0u; i < ready.num_mem_requests; i++) {
		const struct gta4l_wifi_wmi_mem_request *request =
		    &ready.requests[i];
		uint32_t unit_size = (request->unit_size + 3u) & ~3u;

		bytes64 = (uint64_t)request->units * unit_size;
		if (bytes64 == 0u ||
		    bytes64 > GTA4L_WIFI_SMMU_DMA_MAX_BYTES ||
		    w4->chunk_count >= GTA4L_WIFI_WMI_MAX_CHUNKS) {
			GTA4L_WIFI_LOG("w4 wmi mem-req bad idx=%u bytes=%llu",
			    i, (unsigned long long)bytes64);
			return 0;
		}
		memory = wp_w4_alloc(w4, (uint32_t)bytes64, &iova);
		if (memory == NULL) {
			GTA4L_WIFI_LOG("w4 wmi mem-req alloc fail idx=%u "
			    "bytes=%u used=%u", i, (uint32_t)bytes64,
			    w4->used);
			return 0;
		}
		memset(memory, 0, (size_t)bytes64);
		wp_dsb();
		w4->chunks[w4->chunk_count].id = request->id;
		w4->chunks[w4->chunk_count].iova = iova;
		w4->chunks[w4->chunk_count].bytes = (uint32_t)bytes64;
		w4->chunks[w4->chunk_count].upper = 0u;
		w4->chunk_count++;
	}
	w4->wmi_init_len = (uint32_t)gta4l_wifi_wmi_build_init(
	    w4->wmi_tx, sizeof(w4->wmi_tx), w4->chunks, w4->chunk_count,
	    w4->rx_full_reorder, w4->ack_rssi, w4->extend_address);
	if (w4->wmi_init_len == 0u) {
		GTA4L_WIFI_LOG("w4 wmi init build=0");
		return 0;
	}
	w4->wmi_init_built = 1u;
	GTA4L_WIFI_LOG("w4 wmi service-ready fw=0x%x abi=0x%x/%u "
	    "memreq=%u scan_ch=%u svcwords=%u reorder=%u ackrssi=%u "
	    "ext=%u chunks=%u init=%u",
	    ready.fw_build, ready.abi_version, ready.abi_minor,
	    ready.num_mem_requests, ready.scan_channels,
	    ready.service_words, ready.rx_full_reorder, w4->ack_rssi,
	    w4->extend_address, w4->chunk_count, w4->wmi_init_len);
	return 1;
}

static int
wp_w4_htt_prepare(struct wp_w4_state *w4)
{
	uint32_t ring_bytes = GTA4L_WIFI_HTT_RX_RING_ENTRIES * 8u;
	uint32_t buffer_bytes = GTA4L_WIFI_HTT_RX_RING_FILL *
	    GTA4L_WIFI_HTT_RX_BUFFER_BYTES;
	uint32_t frag_bytes = GTA4L_WIFI_HTT_FRAG_DESCRIPTORS *
	    GTA4L_WIFI_HTT_FRAG_DESC_BYTES;

	w4->htt_ring = wp_w4_alloc(w4, ring_bytes, &w4->htt_ring_iova);
	w4->htt_index = wp_w4_alloc(w4, 4u, &w4->htt_index_iova);
	w4->htt_buffers = wp_w4_alloc(w4, buffer_bytes,
	    &w4->htt_buffers_iova);
	w4->htt_frag = wp_w4_alloc(w4, frag_bytes, &w4->htt_frag_iova);
	if (w4->htt_ring == NULL || w4->htt_index == NULL ||
	    w4->htt_buffers == NULL || w4->htt_frag == NULL) {
		GTA4L_WIFI_LOG("w4 htt alloc fail used=%u/%u", w4->used,
		    GTA4L_WIFI_SMMU_DMA_MAX_BYTES);
		return 0;
	}
	if (gta4l_wifi_htt_rx_ring_fill(w4->htt_ring, w4->htt_index,
	    GTA4L_WIFI_HTT_RX_RING_ENTRIES,
	    GTA4L_WIFI_HTT_RX_RING_FILL, w4->htt_buffers_iova,
	    GTA4L_WIFI_HTT_RX_BUFFER_BYTES) != GTA4L_WIFI_OK) {
		GTA4L_WIFI_LOG("w4 htt ring fill fail");
		return 0;
	}
	wp_dsb();
	GTA4L_WIFI_LOG("w4 htt prepared buffers=%u used=%u/%u "
	    "ring=0x%x index=0x%x frag=0x%x", GTA4L_WIFI_HTT_RX_RING_FILL,
	    w4->used, GTA4L_WIFI_SMMU_DMA_MAX_BYTES, w4->htt_ring_iova,
	    w4->htt_index_iova, w4->htt_frag_iova);
	return 1;
}

static int
wp_w4_send_wmi_commands(struct wp_w4_state *w4)
{
	static const struct {
		uint32_t id;
		uint32_t value;
	} pdev_params[7] = {
		{ 0x22u, 1u }, { 0x0au, 1u }, { 0x2cu, 1u },
		{ 0x01u, 3u }, { 0x02u, 3u }, { 0x23u, 0u },
		{ 0x25u, 1u }
	};
	uint64_t now = wp_w4_now_ms();
	size_t length = 0u;
	uint8_t endpoint = (uint8_t)w4->htc_wmi;

	while (w4->wmi_step < 13u) {
		if (w4->wmi_step == 0u) {
			length = gta4l_wifi_htt_build_frag_bank(w4->wmi_tx,
			    sizeof(w4->wmi_tx), w4->htt_frag_iova);
			endpoint = (uint8_t)w4->htc_htt;
		} else if (w4->wmi_step == 1u) {
			length = gta4l_wifi_htt_build_rx_ring(w4->wmi_tx,
			    sizeof(w4->wmi_tx), w4->htt_index_iova,
			    w4->htt_ring_iova);
			endpoint = (uint8_t)w4->htc_htt;
		} else if (w4->wmi_step == 2u) {
			length = gta4l_wifi_htt_build_aggr(w4->wmi_tx,
			    sizeof(w4->wmi_tx));
			endpoint = (uint8_t)w4->htc_htt;
		} else if (w4->wmi_step < 10u) {
			const unsigned int parameter =
			    (unsigned int)(w4->wmi_step - 3u);
			length = gta4l_wifi_wmi_build_pdev_param(w4->wmi_tx,
			    sizeof(w4->wmi_tx), pdev_params[parameter].id,
			    pdev_params[parameter].value);
			endpoint = (uint8_t)w4->htc_wmi;
		} else if (w4->wmi_step == 10u) {
			length = gta4l_wifi_wmi_build_regdomain(w4->wmi_tx,
			    sizeof(w4->wmi_tx));
			endpoint = (uint8_t)w4->htc_wmi;
		} else if (w4->wmi_step == 11u) {
			length = gta4l_wifi_wmi_build_scan_channel_list(
			    w4->wmi_tx, sizeof(w4->wmi_tx));
			endpoint = (uint8_t)w4->htc_wmi;
		} else {
			length = gta4l_wifi_wmi_build_vdev_create(w4->wmi_tx,
			    sizeof(w4->wmi_tx), w4->mac);
			endpoint = (uint8_t)w4->htc_wmi;
		}
		if (length == 0u) {
			GTA4L_WIFI_LOG("w4 wmi build fail step=%u",
			    w4->wmi_step);
			return -1;
		}
		{
			int sent = wp_w4_htc_send(w4, endpoint, w4->wmi_tx,
			    (uint32_t)length);

			if (sent == -2) {
				if (now - w4->wmi_wait_ms >=
				    WP_W4_WMI_CREDIT_TIMEOUT_MS) {
					GTA4L_WIFI_LOG("w4 wmi credit timeout "
					    "step=%u credits=%d", w4->wmi_step,
					    w4->credits[endpoint]);
					return -1;
				}
				return 1;
			}
			if (sent != 0) {
				GTA4L_WIFI_LOG("w4 wmi send fail step=%u "
				    "endpoint=%u status=%d", w4->wmi_step,
				    endpoint, sent);
				return -1;
			}
		}
		w4->wmi_step++;
		w4->wmi_wait_ms = now;
	}
	return 0;
}

static void
wp_w4_step(void)
{
	struct wp_w4_state *w4 = &wp_w4;
	uint64_t now;

	if (w4->started == 0u || w4->failed != 0u ||
	    w4->phase == WP_W4_PH_DONE ||
	    w4->phase == WP_W4_PH_FAILED) {
		return;
	}
	wp_w4_ce_poll(w4);
	now = wp_w4_now_ms();
	if (w4->phase != WP_W4_PH_WAIT_READY &&
	    now - w4->summary_ms >= WP_W4_SUMMARY_MS) {
		w4->summary_ms = now;
		wp_w4_report(w4, 0, w4->phase, NULL);
	}
	switch (w4->phase) {
	case WP_W4_PH_WAIT_READY:
		if (w4->ctl_new != 0u) {
			struct gta4l_wifi_htc_ready ready;
			int sent;

			w4->ctl_new = 0u;
			if (gta4l_wifi_htc_parse_ready(w4->ctl_buf,
			    w4->ctl_len, &ready) != GTA4L_WIFI_OK) {
				wp_w4_fail(w4, "htc-ready-parse");
				return;
			}
			w4->credit_count = ready.credit_count;
			w4->credit_size = ready.credit_size;
			w4->alt_credit_size = ready.alt_credit_size;
			w4->max_eps = ready.max_endpoints;
			w4->bundle = ready.bundle;
			w4->total_credits = 1;
			w4->htc_ready = 1u;
			GTA4L_WIFI_LOG("w4 htc ready credits=%u/%u size=%u "
			    "eps=%u ext=%u ver=%u bundle=%u alt=%u",
			    w4->credit_count, w4->total_credits,
			    w4->credit_size, w4->max_eps, ready.extended,
			    ready.version, w4->bundle, w4->alt_credit_size);
			sent = wp_w4_send_connect(w4,
			    GTA4L_WIFI_HTC_SERVICE_HTT);
			if (sent != 0) {
				GTA4L_WIFI_LOG("w4 htc connect htt send=%d",
				    sent);
				wp_w4_fail(w4, "htc-connect-htt-send");
				return;
			}
			w4->phase = WP_W4_PH_CONNECT_HTT;
			w4->phase_started_ms = now;
		} else if (now - w4->phase_started_ms >=
		    WP_W4_HTC_READY_TIMEOUT_MS) {
			wp_w4_fail(w4, "htc-ready-timeout");
		}
		break;
	case WP_W4_PH_CONNECT_HTT:
		if (w4->ctl_new != 0u) {
			struct gta4l_wifi_htc_connect connect;
			uint8_t ul = 0u;
			uint8_t dl = 0u;
			int sent;

			memset(&connect, 0, sizeof(connect));
			w4->ctl_new = 0u;
			if (gta4l_wifi_htc_parse_connect(w4->ctl_buf,
			    w4->ctl_len, GTA4L_WIFI_HTC_SERVICE_HTT,
			    &connect) != GTA4L_WIFI_OK ||
			    connect.status != 0u ||
			    connect.endpoint >= WP_W4_EP_COUNT ||
			    connect.max_len == 0u ||
			    w4->ep[connect.endpoint].service != 0u ||
			    gta4l_wifi_htc_service_map(
			    GTA4L_WIFI_HTC_SERVICE_HTT, &ul, &dl) !=
			    GTA4L_WIFI_OK) {
				GTA4L_WIFI_LOG("w4 htc htt connect bad "
				    "status=%u eid=%u max=%u",
				    connect.status, connect.endpoint,
				    connect.max_len);
				wp_w4_fail(w4, "htc-connect-htt");
				return;
			}
			w4->ep[connect.endpoint].service =
			    GTA4L_WIFI_HTC_SERVICE_HTT;
			w4->ep[connect.endpoint].max_len = connect.max_len;
			w4->ep[connect.endpoint].ul = ul;
			w4->ep[connect.endpoint].dl = dl;
			w4->ep[connect.endpoint].flow = 0u;
			w4->credits[connect.endpoint] = 0;
			w4->htc_htt = connect.endpoint;
			GTA4L_WIFI_LOG("w4 htc connect htt eid=%u max=%u",
			    connect.endpoint, connect.max_len);
			sent = wp_w4_send_connect(w4,
			    GTA4L_WIFI_HTC_SERVICE_WMI);
			if (sent != 0) {
				GTA4L_WIFI_LOG("w4 htc connect wmi send=%d",
				    sent);
				wp_w4_fail(w4, "htc-connect-wmi-send");
				return;
			}
			w4->phase = WP_W4_PH_CONNECT_WMI;
			w4->phase_started_ms = now;
		} else if (now - w4->phase_started_ms >=
		    WP_W4_HTC_CONNECT_TIMEOUT_MS) {
			wp_w4_fail(w4, "htc-connect-htt-timeout");
		}
		break;
	case WP_W4_PH_CONNECT_WMI:
		if (w4->ctl_new != 0u) {
			struct gta4l_wifi_htc_connect connect;
			uint8_t ul = 0u;
			uint8_t dl = 0u;
			int sent;

			memset(&connect, 0, sizeof(connect));
			w4->ctl_new = 0u;
			if (gta4l_wifi_htc_parse_connect(w4->ctl_buf,
			    w4->ctl_len, GTA4L_WIFI_HTC_SERVICE_WMI,
			    &connect) != GTA4L_WIFI_OK ||
			    connect.status != 0u ||
			    connect.endpoint >= WP_W4_EP_COUNT ||
			    connect.max_len == 0u ||
			    w4->ep[connect.endpoint].service != 0u ||
			    gta4l_wifi_htc_service_map(
			    GTA4L_WIFI_HTC_SERVICE_WMI, &ul, &dl) !=
			    GTA4L_WIFI_OK) {
				GTA4L_WIFI_LOG("w4 htc wmi connect bad "
				    "status=%u eid=%u max=%u",
				    connect.status, connect.endpoint,
				    connect.max_len);
				wp_w4_fail(w4, "htc-connect-wmi");
				return;
			}
			w4->ep[connect.endpoint].service =
			    GTA4L_WIFI_HTC_SERVICE_WMI;
			w4->ep[connect.endpoint].max_len = connect.max_len;
			w4->ep[connect.endpoint].ul = ul;
			w4->ep[connect.endpoint].dl = dl;
			w4->ep[connect.endpoint].flow = 1u;
			w4->credits[connect.endpoint] =
			    w4->total_credits;
			w4->htc_wmi = connect.endpoint;
			GTA4L_WIFI_LOG("w4 htc connect wmi eid=%u max=%u "
			    "credits=%d", connect.endpoint, connect.max_len,
			    w4->credits[connect.endpoint]);
			sent = wp_w4_send_setup_complete(w4);
			if (sent != 0) {
				GTA4L_WIFI_LOG("w4 htc setup-complete send=%d",
				    sent);
				wp_w4_fail(w4, "htc-setup-send");
				return;
			}
			w4->phase = WP_W4_PH_WAIT_SERVICE_READY;
			w4->phase_started_ms = now;
		} else if (now - w4->phase_started_ms >=
		    WP_W4_HTC_CONNECT_TIMEOUT_MS) {
			wp_w4_fail(w4, "htc-connect-wmi-timeout");
		}
		break;
	case WP_W4_PH_WAIT_SERVICE_READY:
		if (w4->svc_rdy_seen != 0u) {
			int sent;

			if (w4->wmi_init_built == 0u &&
			    wp_w4_prepare_service_ready(w4) == 0) {
				wp_w4_fail(w4, "wmi-service-ready");
				return;
			}
			sent = wp_w4_htc_send(w4, (uint8_t)w4->htc_wmi,
			    w4->wmi_tx, w4->wmi_init_len);
			if (sent == -2) {
				if (now - w4->phase_started_ms >=
				    WP_W4_WMI_CREDIT_TIMEOUT_MS) {
					wp_w4_fail(w4, "wmi-init-credit");
				}
				break;
			}
			if (sent != 0) {
				GTA4L_WIFI_LOG("w4 wmi init send=%d", sent);
				wp_w4_fail(w4, "wmi-init-send");
				return;
			}
			GTA4L_WIFI_LOG("w4 wmi init sent len=%u",
			    w4->wmi_init_len);
			w4->phase = WP_W4_PH_WAIT_WMI_READY;
			w4->phase_started_ms = now;
		} else if (now - w4->phase_started_ms >=
		    WP_W4_SERVICE_READY_TIMEOUT_MS) {
			wp_w4_fail(w4, "wmi-service-ready-timeout");
		}
		break;
	case WP_W4_PH_WAIT_WMI_READY:
		if (w4->rdy_seen != 0u) {
			struct gta4l_wifi_wmi_ready_event ready;
			uint8_t version_request[4];
			size_t length;
			int sent;

			if (gta4l_wifi_wmi_parse_ready(w4->rdy,
			    w4->rdy_len, &ready) != GTA4L_WIFI_OK) {
				wp_w4_fail(w4, "wmi-ready-parse");
				return;
			}
			GTA4L_WIFI_LOG("w4 wmi ready sw=0x%x abi=%u "
			    "status=%u", ready.sw_version,
			    ready.abi_version, ready.status);
			if (ready.status != 0u) {
				wp_w4_fail(w4, "wmi-ready-status");
				return;
			}
			if (wp_w4_htt_prepare(w4) == 0) {
				wp_w4_fail(w4, "htt-prepare");
				return;
			}
			length = gta4l_wifi_htt_build_version(version_request,
			    sizeof(version_request));
			sent = wp_w4_htc_send(w4, (uint8_t)w4->htc_htt,
			    version_request, (uint32_t)length);
			if (sent != 0) {
				GTA4L_WIFI_LOG("w4 htt version send=%d", sent);
				wp_w4_fail(w4, "htt-version-send");
				return;
			}
			w4->phase = WP_W4_PH_HTT_VERSION;
			w4->phase_started_ms = now;
		} else if (now - w4->phase_started_ms >=
		    WP_W4_WMI_READY_TIMEOUT_MS) {
			GTA4L_WIFI_LOG("w4 wmi ready timeout last=0x%x "
			    "events=%u", w4->wmi_last, w4->wmi_events);
			wp_w4_fail(w4, "wmi-ready-timeout");
		}
		break;
	case WP_W4_PH_HTT_VERSION:
		if (w4->htt_version != 0u) {
			GTA4L_WIFI_LOG("w4 htt version %u.%u msgs=%u",
			    w4->htt_major, w4->htt_minor,
			    w4->htt_messages);
			w4->phase = WP_W4_PH_WMI_COMMANDS;
			w4->phase_started_ms = now;
			w4->wmi_wait_ms = now;
		} else if (now - w4->phase_started_ms >=
		    WP_W4_HTT_VERSION_TIMEOUT_MS) {
			GTA4L_WIFI_LOG("w4 htt version timeout msgs=%u",
			    w4->htt_messages);
			w4->phase = WP_W4_PH_WMI_COMMANDS;
			w4->phase_started_ms = now;
			w4->wmi_wait_ms = now;
		}
		break;
	case WP_W4_PH_WMI_COMMANDS:
		{
			int result = wp_w4_send_wmi_commands(w4);

			if (result < 0) {
				wp_w4_fail(w4, "wmi-commands");
				return;
			}
			if (result == 0) {
				GTA4L_WIFI_LOG("w4 wmi commands sent=%u "
				    "htt=3 pdev=7 regdomain=1 channels=%u "
				    "vdev=1", w4->wmi_step,
				    (unsigned)GTA4L_WIFI_WMI_CHANNELS);
				w4->phase = WP_W4_PH_SCAN_DELAY;
				w4->phase_started_ms = now;
			}
		}
		break;
	case WP_W4_PH_SCAN_DELAY:
		if (now - w4->phase_started_ms >= WP_W4_SCAN_DELAY_MS) {
			size_t length = gta4l_wifi_wmi_build_start_scan(
			    w4->wmi_tx, sizeof(w4->wmi_tx),
			    w4->scan_number);
			int sent;

			if (length == 0u) {
				wp_w4_fail(w4, "scan-build");
				return;
			}
			sent = wp_w4_htc_send(w4, (uint8_t)w4->htc_wmi,
			    w4->wmi_tx, (uint32_t)length);
			if (sent == -2) {
				if (now - w4->phase_started_ms >=
				    WP_W4_WMI_CREDIT_TIMEOUT_MS) {
					wp_w4_fail(w4, "scan-credit");
				}
				break;
			}
			if (sent != 0) {
				GTA4L_WIFI_LOG("w4 scan send=%d", sent);
				wp_w4_fail(w4, "scan-send");
				return;
			}
			w4->scan_started = 0u;
			w4->scan_completed = 0u;
			w4->scan_reason = 0u;
			w4->scan_events = 0u;
			w4->scan_channels = 0u;
			w4->scan_last_type = 0u;
			w4->scan_last_mhz = 0u;
			w4->scan_bad = 0u;
			GTA4L_WIFI_LOG("w4 scan start id=%u channels=%u",
			    w4->scan_number,
			    (unsigned)GTA4L_WIFI_WMI_CHANNELS);
			w4->phase = WP_W4_PH_SCAN_RUN;
			w4->phase_started_ms = now;
		}
		break;
	case WP_W4_PH_SCAN_RUN:
		if (w4->scan_completed != 0u ||
		    now - w4->phase_started_ms >=
		    WP_W4_SCAN_TIMEOUT_MS) {
			w4->done = 1u;
			w4->phase = WP_W4_PH_DONE;
			wp_w4_report(w4, 1, w4->scan_completed != 0u ? 0u :
			    1u, w4->scan_completed != 0u ? "done" :
			    "timeout");
		}
		break;
	default:
		break;
	}
}

static int
wp_w4_start(struct wp_w3_state *w3)
{
	struct wp_w4_state *w4 = &wp_w4;
	uint64_t seed;

	memset(w4, 0, sizeof(*w4));
	w4->w3 = w3;
	w4->started = 1u;
	w4->started_ms = wp_w4_now_ms();
	w4->summary_ms = w4->started_ms;
	w4->phase_started_ms = w4->started_ms;
	w4->htc_htt = -1;
	w4->htc_wmi = -1;
	seed = w4->started_ms ^ 0x4754414c534d3631ull;
	w4->mac[0] = 0x02u;
	{
		unsigned int i;
		for (i = 1u; i < 6u; i++) {
			seed = seed * 6364136223846793005ull +
			    1442695040888963407ull;
			w4->mac[i] = (uint8_t)(seed >> 40);
		}
	}
	GTA4L_WIFI_LOG("w4 start mode=scan t=%u",
	    (unsigned)w4->started_ms);
	if (wp_w4_smmu_setup(w4) == 0) {
		wp_w4_fail(w4, "smmu-setup");
		return 0;
	}
	if (wp_w4_ce_power_up(w4) != 0) {
		wp_w4_fail(w4, "ce-power-up");
		return 0;
	}
	wp_w4_htc_init(w4);
	wp_w4_ce_start(w4);
	w4->phase = WP_W4_PH_WAIT_READY;
	w4->phase_started_ms = wp_w4_now_ms();
	GTA4L_WIFI_LOG("w4 ce start poll=1 phase=wait-ready");
	return 1;
}

static void
wp_w4_cleanup(struct wp_w4_state *w4)
{
	if (w4->started == 0u) {
		return;
	}
	if (w4->smmu_active != 0u && w4->failed == 0u &&
	    w4->done == 0u) {
		uint32_t gfsr;
		uint32_t gfsynr0;
		uint32_t fsr;
		uint64_t far;
		uint32_t fsynr;

		wp_w4_smmu_report_faults(w4, &gfsr, &gfsynr0, &fsr, &far,
		    &fsynr);
		GTA4L_WIFI_LOG("w4 abort gfsr=%08x gfsynr0=%08x fsr=%08x "
		    "far=%llx fsynr=%08x", gfsr, gfsynr0, fsr,
		    (unsigned long long)far, fsynr);
	}
	wp_w4_smmu_disable(w4);
	if (w4->pool != NULL) {
		ml_io_unmap((vm_offset_t)(uintptr_t)w4->pool,
		    GTA4L_WIFI_SMMU_DMA_MAX_BYTES);
		w4->pool = NULL;
	}
	if (w4->pool_alloc != NULL) {
		IOFreeContiguous(w4->pool_alloc,
		    GTA4L_WIFI_SMMU_DMA_MAX_BYTES);
		w4->pool_alloc = NULL;
	}
	if (w4->tables_alloc != NULL) {
		IOFreeContiguous(w4->tables_alloc, WP_W4_TABLES_ALLOC);
		w4->tables_alloc = NULL;
		w4->tables = NULL;
	}
	GTA4L_WIFI_LOG("w4 cleanup phase=%u failed=%u done=%u",
	    w4->phase, w4->failed, w4->done);
	w4->started = 0u;
	w4->ce_up = 0u;
}

static int
wp_w3_run(struct wp_w2_state *w2, struct wp_w3_state *w3)
{
	struct gta4l_wifi_smem_item desc;
	struct gta4l_wifi_smem_item tx;
	struct gta4l_wifi_smem_item rx;
	uint64_t wait_started;
	uint64_t loop_started;
	uint32_t elapsed = 0u;
	uint32_t remote_valid = 0u;
	uint32_t remote_busy = 0u;
	uint32_t remote_max = 0u;
	uint32_t ri;
	uint32_t i;
	int found = 0;
	int status;
	int result = 0;

	wait_started = wp_w3_now_ms();
	for (;;) {
		status = wp_w3_find_glink(w2, &desc, &tx, &rx);
		if (status == GTA4L_WIFI_OK) {
			found = 1;
			break;
		}
		if (wp_w3_now_ms() - wait_started >=
		    WP_W3_GLINK_WAIT_MS) {
			break;
		}
		IOSleep(WP_W2_MPSS_POLL_MS);
	}
	elapsed = (uint32_t)(wp_w3_now_ms() - wait_started);
	if (found == 0) {
		GTA4L_WIFI_LOG("w3 glink items absent elapsed=%u status=%d",
		    elapsed, status);
		return 0;
	}
	GTA4L_WIFI_LOG("w3 glink items desc=0x%x/%u tx=0x%x/%u "
	    "rx=0x%x/%u wait=%u", desc.offset, desc.bytes, tx.offset,
	    tx.bytes, rx.offset, rx.bytes, elapsed);
	if (desc.bytes < GTA4L_WIFI_GLINK_DESC_BYTES || tx.bytes < 64u ||
	    rx.bytes < 64u ||
	    (uint64_t)tx.offset + tx.bytes > GTA4L_WIFI_SMEM_SIZE ||
	    (uint64_t)rx.offset + rx.bytes > GTA4L_WIFI_SMEM_SIZE ||
	    (uint64_t)desc.offset + desc.bytes > GTA4L_WIFI_SMEM_SIZE) {
		GTA4L_WIFI_LOG("w3 glink items out-of-range");
		return 0;
	}
	w3->glink_io.context = w3;
	w3->glink_io.read32 = wp_glink_read32_cb;
	w3->glink_io.write32 = wp_glink_write32_cb;
	w3->glink_io.barrier = wp_glink_barrier_cb;
	w3->glink_io.kick = wp_glink_kick_cb;
	for (i = 0u; i < WP_W3_LOCAL_INTENTS; i++) {
		w3->intent_pointers[i] = w3->intent_buffers[i];
		w3->intent_sizes[i] = WP_W3_LOCAL_INTENT_BYTES;
	}
	status = gta4l_wifi_glink_init(&w3->glink, &w3->glink_io,
	    desc.offset, tx.offset, tx.bytes, rx.offset, rx.bytes);
	if (status != GTA4L_WIFI_OK) {
		GTA4L_WIFI_LOG("w3 glink init=%d", status);
		return 0;
	}
	status = gta4l_wifi_glink_config_intents(&w3->glink,
	    w3->intent_pointers, w3->intent_sizes,
	    WP_W3_LOCAL_INTENTS);
	if (status != GTA4L_WIFI_OK) {
		GTA4L_WIFI_LOG("w3 glink intents=%d", status);
		return 0;
	}
	w3->glink.reserved = WP_W3_LOCAL_RESERVED;
	w3->glink.data_cb = wp_w3_glink_data_cb;
	w3->glink.data_context = w3;
	status = gta4l_wifi_glink_start(&w3->glink);
	GTA4L_WIFI_LOG("w3 glink start=%d tx=%u rx=%u reserved=%u",
	    status, tx.bytes, rx.bytes, WP_W3_LOCAL_RESERVED);
	if (status != GTA4L_WIFI_OK) {
		return 0;
	}
	loop_started = wp_w3_now_ms();
	w3->smp2p_checked_ms = (uint32_t)loop_started;
	for (;;) {
		status = gta4l_wifi_glink_poll(&w3->glink);
		if (status != GTA4L_WIFI_OK &&
		    status != GTA4L_WIFI_AGAIN) {
			GTA4L_WIFI_LOG("w3 glink poll=%d cmd=%u rx-err=%u",
			    status, w3->glink.last_command,
			    w3->glink.rx_errors);
			w3->glink.failed = 1u;
			break;
		}
		wp_w3_retry_pending(w3);
		wp_w3_tftp_poll(w3);
		wp_w3_check_mpss(w3);
		if (w3->mpss_fatal != 0u) {
			if (w3->crash_logged == 0u) {
				w3->crash_logged = 1u;
				wp_w3_log_crash_reason(w2);
			}
			break;
		}
		if (w3->glink.channel_up != 0u &&
		    w3->glink_up_logged == 0u) {
			w3->glink_up_logged = 1u;
			GTA4L_WIFI_LOG("w3 glink-up version=%u/%u "
			    "open-ack=%u rcid=%u features=0x%x local=%u "
			    "remote=%u reserved=%u",
			    w3->glink.version_acked,
			    w3->glink.remote_version_seen,
			    w3->glink.open_ack_received, w3->glink.rcid,
			    w3->glink.features,
			    (unsigned)w3->glink.local_count,
			    (unsigned)GTA4L_WIFI_GLINK_MAX_REMOTE_INTENTS,
			    w3->glink.reserved);
			if (w3->hello_sent == 0u) {
				if (wp_w3_qrtr_ctrl(w3,
				    GTA4L_WIFI_QRTR_TYPE_HELLO, 0u, 0u, 0u,
				    0u, GTA4L_WIFI_QRTR_NODE_BCAST) == 0) {
					w3->hello_sent = 1u;
					GTA4L_WIFI_LOG("qrtr hello-sent "
					    "bcast=1");
				}
			}
			(void)wp_w3_announce_servers(w3,
			    GTA4L_WIFI_QRTR_NODE_BCAST);
			w3->announce_ms = (uint32_t)wp_w3_now_ms();
			GTA4L_WIFI_LOG("qrtr servers-announced bcast=1");
		}
		wp_w3_wlfw_step(w3);
		if (wp_w4_enable != 0 && w3->wlfw_phase == WP_W3_PH_DONE) {
			if (wp_w4.started == 0u && wp_w4.done == 0u &&
			    wp_w4.failed == 0u) {
				(void)wp_w4_start(w3);
			}
			if (wp_w4.started != 0u) {
				wp_w4_step();
			}
			if (wp_w4.done != 0u || wp_w4.failed != 0u) {
				break;
			}
		}
		w3->loop_ms = (uint32_t)(wp_w3_now_ms() -
		    loop_started);
		if (w3->glink.channel_up != 0u &&
		    w3->glink.failed == 0u &&
		    (uint32_t)wp_w3_now_ms() - w3->announce_ms >=
		    WP_W3_ANNOUNCE_MS &&
		    w3->wlfw_known == 0u) {
			(void)wp_w3_announce_servers(w3,
			    GTA4L_WIFI_QRTR_NODE_BCAST);
			w3->announce_ms = (uint32_t)wp_w3_now_ms();
		}
		if (w3->loop_ms - w3->summary_ms >= WP_W3_SUMMARY_MS) {
			w3->summary_ms = w3->loop_ms;
			remote_valid = 0u;
			remote_busy = 0u;
			remote_max = 0u;
			for (ri = 0u; ri <
			    GTA4L_WIFI_GLINK_MAX_REMOTE_INTENTS; ri++) {
				if (w3->glink.remote[ri].valid != 0u) {
					remote_valid++;
				}
				if (w3->glink.remote[ri].busy != 0u) {
					remote_busy++;
				}
				if (w3->glink.remote[ri].valid != 0u &&
				    w3->glink.remote[ri].size > remote_max) {
					remote_max =
					    w3->glink.remote[ri].size;
				}
			}
			GTA4L_WIFI_LOG("w3-sum t=%u qrx=%u qtx=%u qsrv=%u "
			    "qoth=%u rmtfs=%u/%u/%u rd=%u wr=%u "
			    "servloc=%u/%u tftp=%u/%u/%u wrq=%u/%u/%u "
			    "wlfw=%u/%u/%u state=0x%x pend=%u drop=%u "
			    "gerr=%u rv=%u rb=%u rmax=%u cp=%u tp=%u "
			    "ta=%u tl=%u",
			    w3->loop_ms, w3->qrtr_rx, w3->qrtr_tx,
			    w3->qrtr_servers, w3->qrtr_other,
			    w3->rmtfs.requests, w3->rmtfs_responses,
			    w3->rmtfs.errors, w3->rmtfs.sectors_read,
			    w3->rmtfs.sectors_written,
			    w3->servloc_requests, w3->servloc_responses,
			    w3->tftp_requests, w3->tftp_done,
			    w3->tftp_errors, w3->tftp_wrq_rx,
			    w3->tftp_wrq_requests, w3->tftp_wrq_done,
			    w3->wlfw_requests, w3->wlfw_responses,
			    w3->wlfw_errors, w3->smp2p_last_state,
			    w3->pending_count, w3->pending_drops,
			    w3->glink_errors, remote_valid, remote_busy,
			    remote_max, (unsigned)w3->glink.pending_count,
			    w3->tftp_pending, w3->tftp_await_oack,
			    w3->tftp_last_block);
		}
		if (w3->wlfw_phase != WP_W3_PH_DONE &&
		    w3->wlfw_phase != WP_W3_PH_FAILED &&
		    w3->loop_ms >= WP_W3_MAX_LOOP) {
			GTA4L_WIFI_LOG("w3 loop limit phase=%u",
			    w3->wlfw_phase);
			wp_w3_wlfw_fail(w3, w3->wlfw_phase,
			    "loop-limit");
		}
		IOSleep(WP_W3_POLL_MS);
	}
	if (wp_w4_enable != 0) {
		wp_w4_cleanup(&wp_w4);
	}
	GTA4L_WIFI_LOG("w3 done glink=%u version=%u/%u open=%u "
	    "rcid=%u features=0x%x rx=%u tx=%u kicks=%u qrtr-rx=%u "
	    "qrtr-tx=%u servers=%u other=%u rmtfs-req=%u rmtfs-resp=%u "
	    "rmtfs-err=%u sectors-read=%u sectors-written=%u "
	    "servloc=%u/%u tftp=%u/%u/%u wrq=%u/%u/%u "
	    "wlfw-phase=%u wlfw-req=%u wlfw-resp=%u wlfw-err=%u "
	    "mission=%u fatal=%u drops=%u glink-err=%u loop=%u",
	    w3->glink.channel_up, w3->glink.version_acked,
	    w3->glink.remote_version_seen, w3->glink.open_ack_received,
	    w3->glink.rcid, w3->glink.features, w3->glink.rx_messages,
	    w3->glink.tx_messages, w3->glink.tx_kicks, w3->qrtr_rx,
	    w3->qrtr_tx, w3->qrtr_servers, w3->qrtr_other,
	    w3->rmtfs.requests, w3->rmtfs_responses, w3->rmtfs.errors,
	    w3->rmtfs.sectors_read, w3->rmtfs.sectors_written,
	    w3->servloc_requests, w3->servloc_responses,
	    w3->tftp_requests, w3->tftp_done, w3->tftp_errors,
	    w3->tftp_wrq_rx, w3->tftp_wrq_requests,
	    w3->tftp_wrq_done,
	    w3->wlfw_phase, w3->wlfw_requests, w3->wlfw_responses,
	    w3->wlfw_errors,
	    w3->wlfw_phase == WP_W3_PH_DONE ? 1u : 0u,
	    w3->mpss_fatal != 0u ? 1u : 0u,
	    w3->pending_drops, w3->glink_errors, w3->loop_ms);
	if (wp_w3_complete(w3)) {
		result = 1;
	}
	return result;
}

static void
wp_run_w2(int with_w3)
{
	struct wp_w2_state *w2 = &wp_w2;
	struct gta4l_wifi_scm_call call;
	int rpm_ok = 0;
	int smp2p_ok = 0;
	int fw_ok = 0;
	int pas_ok = 0;
	int mpss_ok = 0;
	int w3_ok = 0;
	int status;

	memset(w2, 0, sizeof(*w2));
	if (with_w3 != 0) {
		GTA4L_WIFI_LOG("start mode=%u probe=w2-mpss+w3-link",
		    wp_w4_enable != 0 ? 4u : 3u);
	} else {
		GTA4L_WIFI_LOG("start mode=2 probe=w2-mpss");
	}
	w2->smem = (uintptr_t)ml_io_map(GTA4L_WIFI_SMEM_BASE,
	    GTA4L_WIFI_SMEM_SIZE);
	if (w2->smem == 0u) {
		GTA4L_WIFI_LOG("smem map=0");
		goto done;
	}
	w2->smem_mapping.base = w2->smem;
	w2->smem_reader.context = &w2->smem_mapping;
	w2->smem_reader.bytes = GTA4L_WIFI_SMEM_SIZE;
	w2->smem_reader.read = wp_smem_read;
	w2->smem_writer.context = w2;
	w2->smem_writer.write = wp_smem_write_cb;
	status = gta4l_wifi_smem_parse_layout(&w2->smem_reader,
	    &w2->smem_layout);
	GTA4L_WIFI_LOG("smem status=%d entries=%u has-global=%u "
	    "has-modem=%u", status, w2->smem_layout.count,
	    w2->smem_layout.has_global, w2->smem_layout.has_modem);
	if (status != GTA4L_WIFI_OK) {
		goto done;
	}
	rpm_ok = wp_w2_rpm_init(w2);
	if (rpm_ok == 0) {
		GTA4L_WIFI_LOG("stage rpm-init failed");
		goto done;
	}
	if (wp_w2_rpm_votes(w2) == 0) {
		GTA4L_WIFI_LOG("stage rpm-votes failed");
		goto done;
	}
	/* rpm_ok stays success only after the critical votes completed. */
	rpm_ok = 1;
	smp2p_ok = wp_w2_smp2p_init(w2);
	if (smp2p_ok == 0) {
		GTA4L_WIFI_LOG("stage smp2p-init failed");
		goto done;
	}
	fw_ok = wp_w2_firmware(w2);
	if (fw_ok == 0) {
		GTA4L_WIFI_LOG("stage firmware failed");
		goto done;
	}
	if (with_w3 != 0 && wp_w3_preload(w2, &wp_w3) == 0) {
		GTA4L_WIFI_LOG("stage w3-preload failed");
		goto done;
	}
	FlushPoC_DcacheRegion((vm_offset_t)w2->modem,
	    GTA4L_WIFI_MODEM_REGION_SIZE);
	wp_dsb();
	GTA4L_WIFI_LOG("pas-flush done");
	gta4l_wifi_scm_pas_auth_and_reset(GTA4L_WIFI_MPSS_PAS_ID, &call);
	if (wp_w2_pas_call(&call, "pas-auth", &pas_ok) == 0) {
		GTA4L_WIFI_LOG("stage pas-auth failed");
		goto done;
	}
	mpss_ok = wp_w2_poll_mpss(w2);
	if (mpss_ok == 0) {
		GTA4L_WIFI_LOG("stage mpss-wait failed");
	}
	if (with_w3 != 0) {
		if (mpss_ok != 0) {
			w3_ok = wp_w3_run(w2, &wp_w3);
			if (w3_ok == 0) {
				GTA4L_WIFI_LOG("stage w3-link failed");
			}
		}
	}
done:
	if (with_w3 != 0) {
		wp_w3_cleanup(&wp_w3);
	}
	wp_w2_cleanup(w2);
	if (with_w3 != 0) {
		GTA4L_WIFI_LOG("done mode=%u rpm=%d smp2p=%d fw=%d pas=%d "
		    "mpss=%d w3=%d w4=%d", wp_w4_enable != 0 ? 4u : 3u,
		    rpm_ok, smp2p_ok, fw_ok, pas_ok, mpss_ok, w3_ok,
		    (wp_w4_enable != 0 && wp_w4.done != 0u &&
		    wp_w4.failed == 0u) ? 1 : 0);
	} else {
		GTA4L_WIFI_LOG("done mode=2 rpm=%d smp2p=%d fw=%d pas=%d "
		    "mpss=%d", rpm_ok, smp2p_ok, fw_ok, pas_ok,
		    mpss_ok);
	}
}

static void
wp_thread(void *arg, wait_result_t wait_result)
{
	unsigned int mode = (unsigned int)(uintptr_t)arg;
	uintptr_t smem;
	uintptr_t smmu;

	(void)wait_result;
	IOSleep(8000);
	wp_w4_enable = (mode == 4u) ? 1 : 0;
	if (mode == 2u || mode == 3u || mode == 4u) {
		wp_run_w2(mode == 3u || mode == 4u);
		thread_terminate(current_thread());
		return;
	}
	GTA4L_WIFI_LOG("start mode=%u probe=w1-readonly", mode);
	smem = (uintptr_t)ml_io_map(GTA4L_WIFI_SMEM_BASE,
	    GTA4L_WIFI_SMEM_SIZE);
	if (smem == 0u) {
		GTA4L_WIFI_LOG("smem map=0");
	} else {
		wp_probe_smem(smem);
	}
	smmu = (uintptr_t)ml_io_map(GTA4L_WIFI_SMMU_BASE,
	    GTA4L_WIFI_SMMU_SIZE);
	if (smmu == 0u) {
		GTA4L_WIFI_LOG("smmu map=0");
	} else {
		wp_probe_smmu(smmu);
	}
	wp_probe_scm();
	GTA4L_WIFI_LOG("done smmu-write=0 rpm-write=0 mpss-boot=0");
	thread_terminate(current_thread());
}

void
gta4l_wifi_probe_start(void)
{
	unsigned int mode = 0u;
	thread_t thread;

	if (gta4l_wifi_probe_ran != 0) {
		return;
	}
	if (!PE_parse_boot_argn(GTA4L_WIFI_ARG, &mode, sizeof(mode)) ||
	    mode == 0u) {
		return;
	}
	if (mode != 1u && mode != 2u && mode != 3u && mode != 4u) {
		GTA4L_WIFI_LOG("unsupported mode=%u", mode);
		return;
	}
	gta4l_wifi_probe_ran = 1;
	if (kernel_thread_start(wp_thread, (void *)(uintptr_t)mode,
	    &thread) != KERN_SUCCESS) {
		GTA4L_WIFI_LOG("thread=0");
		return;
	}
	thread_deallocate(thread);
}
