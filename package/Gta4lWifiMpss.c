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
	struct gta4l_wifi_block_io io;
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
	io.context = &w2->fw;
	io.bytes = 0u;
	io.read = wp_fw_read_cb;
	status = gta4l_wifi_gpt_find(&io, "modem", &partition);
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
	status = gta4l_wifi_fat_mount(&io,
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
#define WP_W3_MAX_LOOP 10000u
#define WP_W3_WLFW_TIMEOUT_MS 10000u
#define WP_W3_SERVICE_TAIL_MS 3000u
#define WP_W3_RMTFS_SIZE 0x00200000u
#define WP_W3_QRTR_TRACE_MAX 48u
#define WP_W3_RMTFS_TRACE_MAX 24u
#define WP_W3_QRTR_PORT_RMTFS 0x4000u
#define WP_W3_QRTR_PORT_WLFW 0x4001u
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
	uint8_t lookup_sent;
	uint32_t rmtfs_responses;
	uint32_t glink_errors;
	uint32_t loop_ms;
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
		GTA4L_WIFI_LOG("glink queue full len=%u drops=%u",
		    (unsigned)length, w3->pending_drops);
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
wp_w3_qrtr_ctrl(struct wp_w3_state *w3, uint32_t cmd, uint32_t a,
    uint32_t b, uint32_t c, uint32_t d, uint32_t dst_node)
{
	uint8_t payload[GTA4L_WIFI_QRTR_CTRL_SIZE];

	wp_put32le(payload + 0u, cmd);
	wp_put32le(payload + 4u, a);
	wp_put32le(payload + 8u, b);
	wp_put32le(payload + 12u, c);
	wp_put32le(payload + 16u, d);
	return wp_w3_qrtr_send(w3, cmd, GTA4L_WIFI_QRTR_PORT_CTRL,
	    dst_node, GTA4L_WIFI_QRTR_PORT_CTRL, payload, sizeof(payload));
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
		GTA4L_WIFI_TRACE("qrtr parse failed len=%u",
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
				GTA4L_WIFI_TRACE("rmtfs rx n=%u txn=%u "
				    "id=0x%x len=%u", w3->rmtfs_trace,
				    (uint32_t)payload[1] |
				    ((uint32_t)payload[2] << 8),
				    (uint32_t)payload[3] |
				    ((uint32_t)payload[4] << 8),
				    (unsigned)payload_length);
			}
			if (w3->shared != NULL) {
				FlushPoC_DcacheRegion(
				    (vm_offset_t)(uintptr_t)w3->shared,
				    WP_W3_RMTFS_SIZE);
			}
			status = gta4l_wifi_rmtfs_handle(&w3->rmtfs,
			    payload, payload_length, w3->rmtfs_reply,
			    sizeof(w3->rmtfs_reply), &reply_length);
			if (w3->shared != NULL) {
				FlushPoC_DcacheRegion(
				    (vm_offset_t)(uintptr_t)w3->shared,
				    WP_W3_RMTFS_SIZE);
			}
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
				if (w3->rmtfs.requests <= 12u ||
				    (op != GTA4L_WIFI_RMTFS_CMD_RW_IOVEC &&
				    op != GTA4L_WIFI_RMTFS_CMD_CLOSE) ||
				    (w3->rmtfs.requests % 64u) == 0u ||
				    w3->rmtfs.last_result != 0u) {
					GTA4L_WIFI_TRACE("rmtfs op=%u req=%u "
					    "caller=%u result=%u error=%u "
					    "read=%u write=%u",
					    op, w3->rmtfs.requests,
					    w3->rmtfs.last_caller,
					    w3->rmtfs.last_result,
					    w3->rmtfs.last_error,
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
		} else if (w3->qrtr_other < 8u) {
			GTA4L_WIFI_TRACE("qrtr data port=0x%x node=%u "
			    "port=0x%x len=%u", dst_port, header.src_node,
			    header.src_port, (unsigned)payload_length);
			w3->qrtr_other++;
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
		if (wp_w3_qrtr_ctrl(w3, GTA4L_WIFI_QRTR_TYPE_NEW_SERVER,
		    GTA4L_WIFI_RMTFS_SERVICE,
		    1u,
		    GTA4L_WIFI_QRTR_LOCAL_NODE,
		    WP_W3_QRTR_PORT_RMTFS, header.src_node) != 0) {
			w3->glink_errors++;
		}
		if (w3->lookup_sent == 0u) {
			if (wp_w3_qrtr_ctrl(w3,
			    GTA4L_WIFI_QRTR_TYPE_NEW_LOOKUP,
			    GTA4L_WIFI_WLFW_SERVICE, 1u, 0u, 0u,
			    header.src_node) == 0) {
				w3->lookup_sent = 1u;
				GTA4L_WIFI_LOG("qrtr lookup-sent svc=%u",
				    GTA4L_WIFI_WLFW_SERVICE);
			}
		}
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
			GTA4L_WIFI_TRACE("qrtr server parse failed len=%u",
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
		if (w3->qrtr_other < 8u) {
			uint32_t service = payload_length >= 20u ?
			    (uint32_t)payload[4] |
			    ((uint32_t)payload[5] << 8) |
			    ((uint32_t)payload[6] << 16) |
			    ((uint32_t)payload[7] << 24) : 0u;

			GTA4L_WIFI_TRACE("qrtr lookup svc=%u node=%u "
			    "port=0x%x", service, header.src_node,
			    header.src_port);
			w3->qrtr_other++;
		}
		return;
	}
	if (w3->qrtr_other < 8u) {
		GTA4L_WIFI_TRACE("qrtr ctrl type=%u node=%u port=0x%x "
		    "len=%u", header.type, header.src_node,
		    header.src_port, (unsigned)payload_length);
		w3->qrtr_other++;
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
wp_w3_assign_rmtfs(struct wp_w3_state *w3)
{
	static const uint32_t from[1] = { GTA4L_WIFI_VMID_HLOS };
	struct gta4l_wifi_scm_vmperm to[2];
	struct gta4l_wifi_scm_call call;
	struct wp_smc_result result;
	int ok = 0;
	int status;

	to[0].vmid = GTA4L_WIFI_VMID_HLOS;
	to[0].perm = GTA4L_WIFI_SCM_PERM_RW;
	to[1].vmid = GTA4L_WIFI_VMID_MSS_MSA;
	to[1].perm = GTA4L_WIFI_SCM_PERM_RW;
	w3->scm_page = IOMallocContiguous(4096u, 4096u, &w3->scm_pa);
	if (w3->scm_page == NULL || w3->scm_pa == 0u) {
		GTA4L_WIFI_LOG("w3-assign meta-alloc=0");
		return 0;
	}
	w3->shared = IOMallocContiguous(WP_W3_RMTFS_SIZE, 4096u,
	    &w3->shared_pa);
	if (w3->shared == NULL || w3->shared_pa == 0u) {
		GTA4L_WIFI_LOG("w3-rmtfs alloc=0");
		return 0;
	}
	memset(w3->scm_page, 0, 4096u);
	memset(w3->shared, 0, WP_W3_RMTFS_SIZE);
	FlushPoC_DcacheRegion((vm_offset_t)(uintptr_t)w3->shared,
	    WP_W3_RMTFS_SIZE);
	wp_dsb();
	status = gta4l_wifi_scm_assign_mem(w3->scm_page, w3->scm_pa,
	    w3->shared_pa, WP_W3_RMTFS_SIZE, from, 1u, to, 2u, &call);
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
	    (unsigned long long)w3->shared_pa, WP_W3_RMTFS_SIZE);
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
	if (w3->scm_page != NULL) {
		IOFreeContiguous(w3->scm_page, 4096u);
		w3->scm_page = NULL;
		w3->scm_pa = 0u;
	}
	if (w3->shared != NULL) {
		IOFreeContiguous(w3->shared, WP_W3_RMTFS_SIZE);
		w3->shared = NULL;
		w3->shared_pa = 0u;
	}
}

static int
wp_w3_preload(struct wp_w2_state *w2, struct wp_w3_state *w3)
{
	const struct gta4l_wifi_firmware_pin *pin;
	struct gta4l_wifi_block_io io;
	struct gta4l_wifi_gpt_partition partition;
	uint64_t partition_bytes;
	uint32_t got = 0u;
	uint32_t i;
	int rc;
	int status;

	memset(w3, 0, sizeof(*w3));
	w3->w2 = w2;
	io.context = &w2->fw;
	io.bytes = 0u;
	io.read = wp_fw_read_cb;
	if (wp_w3_assign_rmtfs(w3) == 0) {
		GTA4L_WIFI_LOG("w3-preload assign failed");
		wp_w3_cleanup(w3);
		return 0;
	}
	gta4l_wifi_rmtfs_init(&w3->rmtfs, w3->shared, w3->shared_pa,
	    WP_W3_RMTFS_SIZE);
	for (i = 0u; i < WP_W3_EFS_FILES; i++) {
		const struct wp_w3_efs_spec *spec =
		    &wp_w3_efs_specs[i];

		status = gta4l_wifi_gpt_find(&io, spec->partition,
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
	status = gta4l_wifi_gpt_find(&io, "apnhlos", &partition);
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
	GTA4L_WIFI_LOG("w3-preload ok efs=%u bdf=%u rmtfs=0x%llx+0x%x",
	    WP_W3_EFS_FILES, w3->bdf_bytes,
	    (unsigned long long)w3->shared_pa, WP_W3_RMTFS_SIZE);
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

static int
wp_w3_run(struct wp_w2_state *w2, struct wp_w3_state *w3)
{
	struct gta4l_wifi_smem_item desc;
	struct gta4l_wifi_smem_item tx;
	struct gta4l_wifi_smem_item rx;
	uint64_t wait_started;
	uint64_t loop_started;
	uint32_t elapsed = 0u;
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
		}
		wp_w3_wlfw_step(w3);
		w3->loop_ms = (uint32_t)(wp_w3_now_ms() -
		    loop_started);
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
	GTA4L_WIFI_LOG("w3 done glink=%u version=%u/%u open=%u "
	    "rcid=%u features=0x%x rx=%u tx=%u kicks=%u qrtr-rx=%u "
	    "qrtr-tx=%u servers=%u rmtfs-req=%u rmtfs-resp=%u "
	    "rmtfs-err=%u sectors-read=%u sectors-written=%u "
	    "wlfw-phase=%u wlfw-req=%u wlfw-resp=%u wlfw-err=%u "
	    "mission=%u drops=%u glink-err=%u loop=%u",
	    w3->glink.channel_up, w3->glink.version_acked,
	    w3->glink.remote_version_seen, w3->glink.open_ack_received,
	    w3->glink.rcid, w3->glink.features, w3->glink.rx_messages,
	    w3->glink.tx_messages, w3->glink.tx_kicks, w3->qrtr_rx,
	    w3->qrtr_tx, w3->qrtr_servers, w3->rmtfs.requests,
	    w3->rmtfs_responses, w3->rmtfs.errors,
	    w3->rmtfs.sectors_read, w3->rmtfs.sectors_written,
	    w3->wlfw_phase, w3->wlfw_requests, w3->wlfw_responses,
	    w3->wlfw_errors,
	    w3->wlfw_phase == WP_W3_PH_DONE ? 1u : 0u,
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
		GTA4L_WIFI_LOG("start mode=3 probe=w2-mpss+w3-link");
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
		GTA4L_WIFI_LOG("done mode=3 rpm=%d smp2p=%d fw=%d pas=%d "
		    "mpss=%d w3=%d", rpm_ok, smp2p_ok, fw_ok, pas_ok,
		    mpss_ok, w3_ok);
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
	if (mode == 2u || mode == 3u) {
		wp_run_w2(mode == 3u);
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
	if (mode != 1u && mode != 2u && mode != 3u) {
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
