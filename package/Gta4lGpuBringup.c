// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * gta4l Adreno 610 GPU G2/G3 bring-up rungs.
 *
 * Entered from the G1 probe thread (Gta4lGpuProbe.c) only for the
 * default-off boot arguments gta4l-gpu=2 and gta4l-gpu=3, after the
 * read-only baseline has been logged.
 *
 * G2: runs the GPUCC/GCC power-up program (Gta4lGpuHw.c), checks both
 * GDSCs and a CP scratch register round trip, programs adreno_smmu
 * context bank 0 for stream 0/mask 1 with a stage-1 table over one
 * contiguous buffer pool, and asks TrustZone to set the CP SMMU aperture
 * when that call exists.
 *
 * G3: adds a630_sqe.fw from super/vendor (SHA-256 pinned), the static A610
 * hw_init program, the ringbuffer and SQE start, CP_ME_INIT, the
 * TrustZone ZAP shader (a610_zap from apnhlos, PAS id 13, pinned) and
 * CP_SET_SECURE_MODE(0), then two fenced submissions that write memory
 * and copy a register through the SMMU. Completion is polled; no GPU
 * interrupt handler is installed.
 *
 * Every failure stops the rung with a GTA4L-GPU log line and a status
 * dump. The GPU, its buffers and the SMMU programming are left in place
 * for the rest of the boot; no reset, RPM vote, PON, IMEM or TCSR write is
 * made.
 */
#include <sys/types.h>
#include <pexpert/pexpert.h>
#include <machine/machine_routines.h>
#include <kern/thread.h>
#include <kern/debug.h>
#include <kern/locks.h>
#include <string.h>

#include "Gta4lGpuCore.h"
#include "Gta4lGpuHw.h"
#include "Gta4lTouchVendor.h"
#include "Gta4lWifiCore.h"

extern void IOSleep(unsigned int milliseconds);
extern void IODelay(unsigned int microseconds);
extern void gta4l_log_flush_now(void);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);
extern void ml_io_unmap(vm_offset_t, vm_size_t);
extern void *IOMallocAligned(vm_size_t size, vm_size_t alignment);
extern void IOFreeAligned(void *address, vm_size_t size);
extern void *IOMallocContiguous(vm_size_t size, vm_size_t alignment,
    uint64_t *physicalAddress);
extern void IOFreeContiguous(void *address, vm_size_t size);
extern int gta4l_gpu_accel_publish(void);
extern void FlushPoC_DcacheRegion(vm_offset_t address, size_t length);
extern int gta4l_emmc_wifi_ready(void);
extern int gta4l_emmc_wifi_read(uint64_t firstSector, uint32_t sectors,
    void *destination);
extern int gta4l_gpu_scm_invoke(uint64_t function, uint64_t arginfo,
    const uint64_t args[4], int64_t *status, uint64_t *result);

void gta4l_gpu_bringup_run(unsigned int mode);
#include "Gta4lGpuService.h"
#include "Gta4lGpuNative.h"

#define GB_LOG(fmt, ...) do { \
	kprintf("GTA4L-GPU " fmt "\n", ##__VA_ARGS__); \
	gta4l_log_flush_now(); \
} while (0)

#define GB_MAP_IO 7u		/* Device-nGnRE */
#define GB_MAP_CACHED 2u	/* VM_WIMG_DEFAULT, for the ZAP carveout */
#define GB_TABLES_BYTES (7u * 4096u)
#define GB_BOUNCE_BYTES 0x10000u
#define GB_VENDOR_FILE_BYTES 0x10000u
#define GB_IDLE_MS 1000u
#define GB_FENCE_MS 1000u
#define GB_SCRATCH_PATTERN 0x47544134u

struct gb_fw_io {
	uint8_t *bounce;
	uint64_t cached;
	int valid;
};

struct gb_fat_bound {
	struct gb_fw_io *fw;
	uint64_t limit;		/* partition end, in bytes */
};

struct gb_state {
	unsigned int mode;
	uintptr_t base[GTA4L_GPU_BLOCK_COUNT];
	uint32_t size[GTA4L_GPU_BLOCK_COUNT];
	uint32_t bad_access;
	uintptr_t smmu;
	struct gta4l_gpu_smmu_id smmu_id;
	uint32_t smr_index;
	uint32_t cb_base;
	uint8_t *tables_alloc;
	uint64_t tables_pa;
	uint8_t *pool;
	uint64_t pool_pa;
	uint64_t iova;
	uint32_t whereami;
	uint32_t sqe_version;
	uint8_t *sqe_file;	/* rung 6: the whole pinned file, kept */
	uint32_t sqe_bytes;
	struct gta4l_gpu_ring ring;
	struct gb_fw_io fw;
	struct gta4l_wifi_block_io io;
	struct gb_fat_bound fat_bound;
	struct gta4l_wifi_block_io fat_io;
};

static struct gb_state gb;
static uint32_t gb_smr[GTA4L_GPU_SMMU_MAX_SMR];
static uint32_t gb_s2cr[GTA4L_GPU_SMMU_MAX_SMR];

static inline void
gb_dsb(void)
{
#if defined(__aarch64__)
	__asm__ volatile("dsb sy" ::: "memory");
#else
	__asm__ volatile("" ::: "memory");
#endif
}

static inline uint32_t
gb_rd(uintptr_t base, uint32_t offset)
{
	return *(volatile uint32_t *)(base + offset);
}

static inline void
gb_wr(uintptr_t base, uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)(base + offset) = value;
	gb_dsb();
}

/* ---- Step-program MMIO over the mapped windows ------------------------- */
static uint32_t
gb_mmio_read(void *context, uint32_t block, uint32_t offset)
{
	struct gb_state *s = context;

	if (block >= GTA4L_GPU_BLOCK_COUNT || s->base[block] == 0u ||
	    offset > s->size[block] - 4u) {
		s->bad_access++;
		return 0xffffffffu;
	}
	return gb_rd(s->base[block], offset);
}

static void
gb_mmio_write(void *context, uint32_t block, uint32_t offset, uint32_t value)
{
	struct gb_state *s = context;

	if (block >= GTA4L_GPU_BLOCK_COUNT || s->base[block] == 0u ||
	    offset > s->size[block] - 4u) {
		s->bad_access++;
		return;
	}
	gb_wr(s->base[block], offset, value);
}

static void
gb_mmio_delay(void *context, uint32_t microseconds)
{
	(void)context;
	IODelay(microseconds);
}

static const struct gta4l_gpu_mmio gb_mmio = {
	&gb, gb_mmio_read, gb_mmio_write, gb_mmio_delay
};

static uint32_t
gb_kgsl(uint32_t dword)
{
	return gb_mmio_read(&gb, GTA4L_GPU_BLOCK_KGSL, GTA4L_GPU_KGSL_REG(dword));
}

static void
gb_kgsl_write(uint32_t dword, uint32_t value)
{
	gb_mmio_write(&gb, GTA4L_GPU_BLOCK_KGSL, GTA4L_GPU_KGSL_REG(dword),
	    value);
}

static void
gb_kgsl_write64(uint32_t dword, uint64_t value)
{
	gb_kgsl_write(dword, (uint32_t)value);
	gb_kgsl_write(dword + 1u, (uint32_t)(value >> 32));
}

static int
gb_map(void)
{
	static const struct {
		uint32_t phys;
		uint32_t bytes;
	} windows[GTA4L_GPU_BLOCK_COUNT] = {
		{ GTA4L_GPU_GCC_BASE, GTA4L_GPU_GCC_SIZE },
		{ GTA4L_GPU_GPUCC_BASE, GTA4L_GPU_GPUCC_SIZE },
		{ GTA4L_GPU_KGSL_BASE, GTA4L_GPU_KGSL_SIZE },
		{ GTA4L_GPU_GMU_WRAPPER_BASE, GTA4L_GPU_GMU_WRAPPER_SIZE },
	};
	uint32_t i;

	for (i = 0u; i < GTA4L_GPU_BLOCK_COUNT; i++) {
		gb.base[i] = (uintptr_t)ml_io_map_unmappable(windows[i].phys,
		    windows[i].bytes, GB_MAP_IO);
		gb.size[i] = windows[i].bytes;
		if (gb.base[i] == 0u) {
			GB_LOG("g2 map block=%u phys=0x%x=0", i, windows[i].phys);
			return 0;
		}
	}
	gb.smmu = (uintptr_t)ml_io_map_unmappable(GTA4L_GPU_SMMU_BASE,
	    GTA4L_GPU_SMMU_SIZE, GB_MAP_IO);
	if (gb.smmu == 0u) {
		GB_LOG("g2 map smmu=0");
		return 0;
	}
	return 1;
}

static void
gb_dump(const char *tag)
{
	uint32_t fsr = 0u;
	uint64_t far = 0u;
	uint32_t fsynr0 = 0u;

	if (gb.smmu != 0u && gb.cb_base != 0u) {
		fsr = gb_rd(gb.smmu, gb.cb_base + GTA4L_GPU_SMMU_CB_FSR);
		far = (uint64_t)gb_rd(gb.smmu, gb.cb_base +
		    GTA4L_GPU_SMMU_CB_FAR) | ((uint64_t)gb_rd(gb.smmu,
		    gb.cb_base + GTA4L_GPU_SMMU_CB_FAR + 4u) << 32);
		fsynr0 = gb_rd(gb.smmu, gb.cb_base + GTA4L_GPU_SMMU_CB_FSYNR0);
	}
	GB_LOG("%s status=%08x status3=%08x int0=%08x hw-fault=%08x "
	    "cp-int=%08x cp-status1=%08x rptr=%u wptr=%u gfsr=%08x "
	    "cb-fsr=%08x cb-far=0x%llx cb-fsynr0=%08x bad=%u", tag,
	    gb_kgsl(GTA4L_A6XX_RBBM_STATUS), gb_kgsl(GTA4L_A6XX_RBBM_STATUS3),
	    gb_kgsl(GTA4L_A6XX_RBBM_INT_0_STATUS),
	    gb_kgsl(GTA4L_A6XX_CP_HW_FAULT),
	    gb_kgsl(GTA4L_A6XX_CP_INTERRUPT_STATUS),
	    gb_kgsl(GTA4L_A6XX_CP_STATUS_1), gb_kgsl(GTA4L_A6XX_CP_RB_RPTR),
	    gb_kgsl(GTA4L_A6XX_CP_RB_WPTR),
	    gb.smmu != 0u ? gb_rd(gb.smmu, GTA4L_GPU_SMMU_REG_GFSR) : 0u,
	    fsr, (unsigned long long)far, fsynr0, gb.bad_access);
}

static int
gb_scm(const struct gta4l_wifi_scm_call *call, const char *label)
{
	int64_t status = -1;
	uint64_t result = 0u;
	int ok;

	(void)gta4l_gpu_scm_invoke(call->function, call->arginfo, call->args,
	    &status, &result);
	ok = gta4l_wifi_scm_call_ok(status, result);
	GB_LOG("tz %s fn=0x%llx status=%d result=0x%llx ok=%d", label,
	    (unsigned long long)call->function, (int)status,
	    (unsigned long long)result, ok);
	return ok;
}

static int
gb_scm_available(uint32_t service, uint32_t command)
{
	struct gta4l_wifi_scm_call call;
	int64_t status = -1;
	uint64_t result = 0u;

	gta4l_wifi_scm_is_call_available(service, command, &call);
	(void)gta4l_gpu_scm_invoke(call.function, call.arginfo, call.args,
	    &status, &result);
	return gta4l_wifi_scm_result_supported(status, result);
}

/* ---- G2: power ----------------------------------------------------------- */
static int
gb_power(void)
{
	struct gta4l_gpu_step_result result;
	const struct gta4l_gpu_step *steps;
	size_t count = 0u;
	uint32_t cx;
	uint32_t gx;
	uint32_t scratch;
	int status;

	steps = gta4l_gpu_power_program(&count);
	status = gta4l_gpu_run_steps(&gb_mmio, steps, count, &result);
	if (status != GTA4L_GPU_OK) {
		GB_LOG("g2 power status=%d step=%u name=%s last=%08x bad=%u",
		    status, (unsigned int)result.failed_index,
		    result.failed_index < count ?
		    steps[result.failed_index].name : "?", result.last_value,
		    gb.bad_access);
		return 0;
	}
	/* Diagnostic gta4l-gpu-xo=1: gfx3d from the 19.2 MHz XO (RCG source 0,
	 * no divider) instead of 320 MHz, so a hardware run can tell a load the
	 * unvoted CX rail cannot carry from a fault in the work itself. */
	if (PE_parse_boot_argn("gta4l-gpu-xo", &scratch, sizeof(scratch)) &&
	    scratch == 1u) {
		unsigned int spins;

		gb_mmio_write(&gb, GTA4L_GPU_BLOCK_GPUCC,
		    GTA4L_GPU_CC_GX_GFX3D_CMD_RCGR + GTA4L_GPU_RCG_CFG, 0u);
		gb_mmio_write(&gb, GTA4L_GPU_BLOCK_GPUCC,
		    GTA4L_GPU_CC_GX_GFX3D_CMD_RCGR,
		    gb_mmio_read(&gb, GTA4L_GPU_BLOCK_GPUCC,
		    GTA4L_GPU_CC_GX_GFX3D_CMD_RCGR) | GTA4L_GPU_RCG_CMD_UPDATE);
		for (spins = 0u; spins < 500u &&
		    (gb_mmio_read(&gb, GTA4L_GPU_BLOCK_GPUCC,
		    GTA4L_GPU_CC_GX_GFX3D_CMD_RCGR) &
		    GTA4L_GPU_RCG_CMD_UPDATE) != 0u; spins++) {
			IODelay(1u);
		}
		GB_LOG("g2 gfx3d xo spins=%u", spins);
	}
	cx = gb_mmio_read(&gb, GTA4L_GPU_BLOCK_GPUCC,
	    GTA4L_GPU_CC_CX_GDS_HW_CTRL);
	gx = gb_mmio_read(&gb, GTA4L_GPU_BLOCK_GPUCC, GTA4L_GPU_CC_GX_GDSCR);
	GB_LOG("g2 power ok steps=%u skipped=%u cx-hw=%08x gx=%08x pll1=%08x "
	    "gfx3d-cfg=%08x", (unsigned int)result.executed,
	    (unsigned int)result.skipped, cx, gx,
	    gb_mmio_read(&gb, GTA4L_GPU_BLOCK_GPUCC,
	    GTA4L_GPU_CC_PLL1 + GTA4L_GPU_PLL_MODE),
	    gb_mmio_read(&gb, GTA4L_GPU_BLOCK_GPUCC,
	    GTA4L_GPU_CC_GX_GFX3D_CMD_RCGR + GTA4L_GPU_RCG_CFG));
	if ((cx & GTA4L_GPU_GDSC_PWR_ON) == 0u ||
	    (gx & GTA4L_GPU_GDSC_PWR_ON) == 0u || gb.bad_access != 0u) {
		return 0;
	}
	/* The GPU register file answers: CP scratch round trip. */
	gb_kgsl_write(GTA4L_A6XX_CP_SCRATCH(7), GB_SCRATCH_PATTERN);
	scratch = gb_kgsl(GTA4L_A6XX_CP_SCRATCH(7));
	GB_LOG("g2 core status=%08x scratch=%08x match=%d",
	    gb_kgsl(GTA4L_A6XX_RBBM_STATUS), scratch,
	    scratch == GB_SCRATCH_PATTERN);
	return scratch == GB_SCRATCH_PATTERN;
}

/* ---- G2: adreno_smmu ----------------------------------------------------- */
static int
gb_smmu(void)
{
	struct gta4l_gpu_smmu_choice choice;
	struct gta4l_wifi_smmu_config config;
	uint64_t l3_pa[GTA4L_WIFI_SMMU_L3_PAGES];
	uint32_t scr0;
	uint32_t stale;
	uint32_t i;
	int status;

	scr0 = gb_rd(gb.smmu, GTA4L_GPU_SMMU_REG_SCR0);
	status = gta4l_gpu_smmu_decode(gb_rd(gb.smmu, GTA4L_GPU_SMMU_REG_ID0),
	    gb_rd(gb.smmu, GTA4L_GPU_SMMU_REG_ID1),
	    gb_rd(gb.smmu, GTA4L_GPU_SMMU_REG_ID2), GTA4L_GPU_SMMU_SIZE,
	    &gb.smmu_id);
	GB_LOG("g2 smmu scr0=%08x status=%d smr=%u cb=%u ias=%u oas=%u ubs=%u "
	    "s1=%u 4k=%u exids=%u", scr0, status, gb.smmu_id.nsmrg,
	    gb.smmu_id.numcb, gb.smmu_id.ias_bits, gb.smmu_id.oas_bits,
	    gb.smmu_id.ubs_bits, gb.smmu_id.s1ts, gb.smmu_id.ptfs_4k,
	    gb.smmu_id.exids);
	/* sCR0.CLIENTPD bypasses every context: IOVAs would reach DRAM
	 * untranslated, so the rung stops instead of reprogramming sCR0. */
	if (status != GTA4L_GPU_OK || (scr0 & 1u) != 0u ||
	    gb.smmu_id.s1ts == 0u || gb.smmu_id.ptfs_4k == 0u ||
	    gb.smmu_id.oas_bits < 36u) {
		GB_LOG("g2 smmu unusable");
		return 0;
	}
	for (i = 0u; i < gb.smmu_id.nsmrg; i++) {
		gb_smr[i] = gb_rd(gb.smmu, GTA4L_GPU_SMMU_REG_SMR(i));
		gb_s2cr[i] = gb_rd(gb.smmu, GTA4L_GPU_SMMU_REG_S2CR(i));
	}
	status = gta4l_gpu_smmu_choose(&gb.smmu_id, gb_smr, gb_s2cr, &choice);
	GB_LOG("g2 smmu choose status=%d smr=%d reused=%u cb=%d cb0-busy=%u",
	    status, choice.smr_index, choice.reused_smr, choice.cb,
	    choice.cb_busy);
	if (status != GTA4L_GPU_OK) {
		return 0;
	}
	gb.smr_index = (uint32_t)choice.smr_index;
	gb.cb_base = gta4l_gpu_smmu_cb_base(&gb.smmu_id, 0u);

	gb.tables_alloc = IOMallocContiguous(GB_TABLES_BYTES, 4096u,
	    &gb.tables_pa);
	gb.pool = IOMallocContiguous(GTA4L_GPU_POOL_BYTES, 4096u, &gb.pool_pa);
	if (gb.tables_alloc == NULL || gb.pool == NULL ||
	    (gb.tables_pa & 4095u) != 0u || (gb.pool_pa & 4095u) != 0u) {
		GB_LOG("g2 smmu alloc tables=%d pool=%d",
		    gb.tables_alloc != NULL, gb.pool != NULL);
		return 0;
	}
	memset(gb.tables_alloc, 0, GB_TABLES_BYTES);
	memset(gb.pool, 0, GTA4L_GPU_POOL_BYTES);
	for (i = 0u; i < GTA4L_WIFI_SMMU_L3_PAGES; i++) {
		l3_pa[i] = gb.tables_pa + (2u + i) * 4096u;
	}
	status = gta4l_wifi_smmu_init(
	    (struct gta4l_wifi_smmu_tables *)(void *)gb.tables_alloc,
	    gb.tables_pa, gb.tables_pa + 4096u, l3_pa);
	if (status == GTA4L_WIFI_OK) {
		status = gta4l_wifi_smmu_map(
		    (struct gta4l_wifi_smmu_tables *)(void *)gb.tables_alloc,
		    GTA4L_GPU_IOVA_BASE, gb.pool_pa, GTA4L_GPU_POOL_BYTES,
		    GTA4L_WIFI_SMMU_DEFAULT_ATTR);
	}
	if (status == GTA4L_WIFI_OK &&
	    gta4l_gpu_smmu_allow_exec(
	    (struct gta4l_wifi_smmu_tables *)(void *)gb.tables_alloc,
	    GTA4L_GPU_IOVA_BASE, GTA4L_GPU_POOL_BYTES) < 0) {
		status = GTA4L_WIFI_FORMAT;
	}
	/* G3b: the GOP framebuffer's first 1 MiB (rows 0..218) as a 2D
	 * destination, mapped before the bank is enabled. */
	if (status == GTA4L_WIFI_OK && gb.mode >= GTA4L_GPU_MODE_G3B) {
		status = gta4l_wifi_smmu_map(
		    (struct gta4l_wifi_smmu_tables *)(void *)gb.tables_alloc,
		    GTA4L_GPU_GOP_IOVA, GTA4L_GPU_GOP_BASE,
		    GTA4L_GPU_GOP_MAP_BYTES, GTA4L_WIFI_SMMU_DEFAULT_ATTR);
	}
	if (status == GTA4L_WIFI_OK &&
	    gta4l_gpu_smmu_set_readonly(
	    (struct gta4l_wifi_smmu_tables *)(void *)gb.tables_alloc,
	    GTA4L_GPU_IOVA_BASE + GTA4L_GPU_POOL_SQE,
	    GTA4L_GPU_SQE_MAX_BYTES) < 0) {
		status = GTA4L_WIFI_FORMAT;
	}
	if (status == GTA4L_WIFI_OK) {
		status = gta4l_wifi_smmu_config_build(&config, gb.smr_index,
		    0u, gb.tables_pa);
	}
	if (status != GTA4L_WIFI_OK) {
		GB_LOG("g2 smmu tables status=%d", status);
		return 0;
	}
	gb.iova = GTA4L_GPU_IOVA_BASE;
	if (gb.smmu_id.exids != 0u) {
		config.smr = ((uint32_t)GTA4L_GPU_SMMU_SID_MASK << 16) |
		    GTA4L_GPU_SMMU_SID;
		config.s2cr |= GTA4L_GPU_SMMU_S2CR_EXIDVALID;
	} else {
		config.smr = GTA4L_GPU_SMMU_SMR_GPU;
	}
	FlushPoC_DcacheRegion((vm_offset_t)(uintptr_t)gb.tables_alloc,
	    GB_TABLES_BYTES);
	FlushPoC_DcacheRegion((vm_offset_t)(uintptr_t)gb.pool,
	    GTA4L_GPU_POOL_BYTES);
	gb_dsb();
	stale = gb_rd(gb.smmu, GTA4L_GPU_SMMU_REG_GFSR);
	if (stale != 0u) {
		gb_wr(gb.smmu, GTA4L_GPU_SMMU_REG_GFSR, stale);
	}
	stale = gb_rd(gb.smmu, gb.cb_base + GTA4L_GPU_SMMU_CB_FSR);
	if (stale != 0u) {
		gb_wr(gb.smmu, gb.cb_base + GTA4L_GPU_SMMU_CB_FSR, stale);
	}
	/* Same order and values as the hardware-verified Wi-Fi W4 bank. */
	gb_wr(gb.smmu, gb.cb_base + GTA4L_GPU_SMMU_CB_SCTLR, 0u);
	gb_wr(gb.smmu, gb.smmu_id.gr1_offset + GTA4L_GPU_SMMU_GR1_CBA2R(0),
	    config.cba2r);
	gb_wr(gb.smmu, gb.smmu_id.gr1_offset + GTA4L_GPU_SMMU_GR1_CBAR(0),
	    config.cbar);
	gb_wr(gb.smmu, gb.cb_base + GTA4L_GPU_SMMU_CB_TCR2, config.tcr2);
	gb_wr(gb.smmu, gb.cb_base + GTA4L_GPU_SMMU_CB_TCR, config.tcr);
	gb_wr(gb.smmu, gb.cb_base + GTA4L_GPU_SMMU_CB_TTBR0,
	    (uint32_t)config.ttbr0);
	gb_wr(gb.smmu, gb.cb_base + GTA4L_GPU_SMMU_CB_TTBR0 + 4u,
	    (uint32_t)(config.ttbr0 >> 32));
	gb_wr(gb.smmu, gb.cb_base + GTA4L_GPU_SMMU_CB_TTBR1, 0u);
	gb_wr(gb.smmu, gb.cb_base + GTA4L_GPU_SMMU_CB_TTBR1 + 4u, 0u);
	gb_wr(gb.smmu, gb.cb_base + GTA4L_GPU_SMMU_CB_MAIR0, config.mair0);
	gb_wr(gb.smmu, gb.cb_base + GTA4L_GPU_CB_MAIR1, config.mair1);
	gb_wr(gb.smmu, GTA4L_GPU_SMMU_REG_S2CR(gb.smr_index), config.s2cr);
	gb_wr(gb.smmu, GTA4L_GPU_SMMU_REG_SMR(gb.smr_index), config.smr);
	gb_wr(gb.smmu, gb.cb_base + GTA4L_GPU_SMMU_CB_SCTLR, config.sctlr);
	gb_wr(gb.smmu, gb.cb_base + GTA4L_GPU_CB_TLBIASID, 0u);
	gb_wr(gb.smmu, gb.cb_base + GTA4L_GPU_CB_TLBSYNC, 0u);
	for (i = 0u; i < 1000u; i++) {
		if ((gb_rd(gb.smmu, gb.cb_base + GTA4L_GPU_CB_TLBSTATUS) &
		    1u) == 0u) {
			break;
		}
		IODelay(1u);
	}
	if (gb_rd(gb.smmu, gb.smmu_id.gr1_offset +
	    GTA4L_GPU_SMMU_GR1_CBAR(0)) != config.cbar ||
	    gb_rd(gb.smmu, gb.cb_base + GTA4L_GPU_SMMU_CB_SCTLR) !=
	    config.sctlr ||
	    gb_rd(gb.smmu, GTA4L_GPU_SMMU_REG_SMR(gb.smr_index)) != config.smr ||
	    gb_rd(gb.smmu, GTA4L_GPU_SMMU_REG_S2CR(gb.smr_index)) !=
	    config.s2cr) {
		GB_LOG("g2 smmu readback fail");
		return 0;
	}
	GB_LOG("g2 smmu prog smr=%u cb=0 smr-val=%08x s2cr=%08x tcr=%08x "
	    "tcr2=%08x sctlr=%08x iova=0x%llx pool=%u tlb=%u",
	    gb.smr_index, config.smr, config.s2cr, config.tcr, config.tcr2,
	    config.sctlr, (unsigned long long)gb.iova, GTA4L_GPU_POOL_BYTES,
	    i);
	if (gb_scm_available(GTA4L_GPU_SCM_SVC_MP,
	    GTA4L_GPU_SCM_MP_CP_SMMU_APERTURE)) {
		struct gta4l_wifi_scm_call call;

		gta4l_gpu_scm_smmu_aperture(0u, &call);
		(void)gb_scm(&call, "smmu-aperture");
	} else {
		GB_LOG("tz smmu-aperture unavailable");
	}
	return 1;
}

/* ---- Firmware transport ------------------------------------------------- */
static int
gb_fw_read(void *context, uint64_t offset, void *destination, uint32_t bytes)
{
	struct gb_fw_io *fw = context;
	uint8_t *out = destination;

	if (fw == NULL || fw->bounce == NULL ||
	    (destination == NULL && bytes != 0u)) {
		return 1;
	}
	while (bytes != 0u) {
		uint64_t block = offset & ~(uint64_t)(GB_BOUNCE_BYTES - 1u);
		uint32_t within = (uint32_t)(offset & (GB_BOUNCE_BYTES - 1u));
		uint32_t chunk = GB_BOUNCE_BYTES - within;

		if (chunk > bytes) {
			chunk = bytes;
		}
		if (!fw->valid || fw->cached != block) {
			fw->valid = 0;
			if (gta4l_emmc_wifi_read(block / GTA4L_WIFI_SECTOR_BYTES,
			    GB_BOUNCE_BYTES / GTA4L_WIFI_SECTOR_BYTES,
			    fw->bounce) == 0) {
				return 1;
			}
			fw->cached = block;
			fw->valid = 1;
		}
		memcpy(out, fw->bounce + within, chunk);
		out += chunk;
		offset += chunk;
		bytes -= chunk;
	}
	return 0;
}

/* apnhlos's FAT claims more sectors than its partition; reads past the
 * partition end are refused. */
static int
gb_fat_bounded_read(void *context, uint64_t offset, void *destination,
    uint32_t bytes)
{
	struct gb_fat_bound *bound = context;

	if (bound == NULL || offset > bound->limit ||
	    bytes > bound->limit - offset) {
		return 1;
	}
	return gb_fw_read(bound->fw, offset, destination, bytes);
}

static int
gb_vendor_read(void *context, uint64_t first_sector, uint32_t sectors,
    void *destination)
{
	(void)context;
	return gta4l_emmc_wifi_read(first_sector, sectors, destination);
}

static int
gb_fw_open(void)
{
	uint32_t waited = 0u;

	while (gta4l_emmc_wifi_ready() == 0 && waited <= 10000u) {
		IOSleep(50);
		waited += 50u;
	}
	if (gta4l_emmc_wifi_ready() == 0) {
		GB_LOG("g3 fw emmc-wait=%u timeout", waited);
		return 0;
	}
	if (gb.fw.bounce == NULL) {
		gb.fw.bounce = IOMallocAligned(GB_BOUNCE_BYTES, 4096u);
	}
	if (gb.fw.bounce == NULL) {
		GB_LOG("g3 fw bounce=0");
		return 0;
	}
	gb.fw.valid = 0;
	gb.io.context = &gb.fw;
	gb.io.bytes = 0u;
	gb.io.read = gb_fw_read;
	GB_LOG("g3 fw emmc-wait=%u", waited);
	return 1;
}

/* a630_sqe.fw from super -> vendor -> /firmware, SHA-256 pinned. */
static int
gb_sqe(void)
{
	const struct gta4l_wifi_firmware_pin *pin;
	struct gta4l_wifi_gpt_partition super;
	struct gta4l_touch_vendor_map map;
	struct gta4l_touch_vendor_io io;
	uint8_t *scratch;
	uint8_t *file;
	uint32_t reason = 0u;
	uint32_t got = 0u;
	int status;
	int ok = 0;

	status = gta4l_wifi_gpt_find(&gb.io, "super", &super);
	GB_LOG("g3 sqe gpt status=%d first=%llu last=%llu", status,
	    (unsigned long long)super.first_lba,
	    (unsigned long long)super.last_lba);
	if (status != GTA4L_WIFI_OK || super.sector_size !=
	    GTA4L_WIFI_SECTOR_BYTES) {
		return 0;
	}
	scratch = IOMallocAligned(GTA4L_TOUCH_VENDOR_BLOCK_BYTES, 4096u);
	file = IOMallocAligned(GB_VENDOR_FILE_BYTES, 4096u);
	if (scratch == NULL || file == NULL) {
		GB_LOG("g3 sqe alloc=0");
		goto out;
	}
	if (gta4l_emmc_wifi_read(super.first_lba +
	    GTA4L_TOUCH_VENDOR_LP_OFFSET / GTA4L_WIFI_SECTOR_BYTES,
	    GTA4L_TOUCH_VENDOR_BLOCK_BYTES / GTA4L_WIFI_SECTOR_BYTES,
	    scratch) == 0) {
		GB_LOG("g3 sqe lp-read=0");
		goto out;
	}
	if (!gta4l_touch_vendor_find_partition(scratch,
	    GTA4L_TOUCH_VENDOR_BLOCK_BYTES, super.first_lba,
	    super.last_lba - super.first_lba + 1u, "vendor", &map, &reason)) {
		GB_LOG("g3 sqe vendor: %s",
		    gta4l_touch_vendor_reason_string(reason));
		goto out;
	}
	io.context = NULL;
	io.read = gb_vendor_read;
	io.block = scratch;
	io.block_bytes = GTA4L_TOUCH_VENDOR_BLOCK_BYTES;
	if (!gta4l_touch_vendor_read_file(&io, &map, GTA4L_GPU_SQE_NAME, file,
	    GB_VENDOR_FILE_BYTES, &got, &reason)) {
		GB_LOG("g3 sqe read: %s",
		    gta4l_touch_vendor_reason_string(reason));
		goto out;
	}
	pin = gta4l_gpu_firmware_pin_find(GTA4L_GPU_SQE_NAME);
	if (pin == NULL || gta4l_wifi_firmware_verify(file, got, pin) !=
	    GTA4L_WIFI_OK) {
		GB_LOG("g3 sqe bytes=%u pin=mismatch", got);
		goto out;
	}
	status = gta4l_gpu_sqe_check(file, got, &gb.sqe_version, &gb.whereami);
	GB_LOG("g3 sqe bytes=%u pin=ok version=0x%x whereami=%u status=%d",
	    got, gb.sqe_version, gb.whereami, status);
	if (status != GTA4L_GPU_OK) {
		goto out;
	}
	if (gb.mode == GTA4L_GPU_MODE_NATIVE) {
		/* NativeAdreno copies it into its own SQE buffer. */
		gb.sqe_file = file;
		gb.sqe_bytes = got;
		file = NULL;
	} else {
		/* The CP fetches the microcode after the file's first dword. */
		memcpy(gb.pool + GTA4L_GPU_POOL_SQE, file + 4u, got - 4u);
	}
	ok = 1;
out:
	if (file != NULL) {
		IOFreeAligned(file, GB_VENDOR_FILE_BYTES);
	}
	if (scratch != NULL) {
		IOFreeAligned(scratch, GTA4L_TOUCH_VENDOR_BLOCK_BYTES);
	}
	return ok;
}

/* ---- G3: ring ------------------------------------------------------------- */
static uint32_t
gb_memptr(uint32_t offset)
{
	uint8_t *p = gb.pool + GTA4L_GPU_POOL_MEMPTRS;

	FlushPoC_DcacheRegion((vm_offset_t)(uintptr_t)p, 4096u);
	gb_dsb();
	return *(volatile uint32_t *)(void *)(p + offset);
}

static void
gb_submit(void)
{
	if (gb.whereami != 0u) {
		(void)gta4l_gpu_emit_where_am_i(&gb.ring, gb.iova +
		    GTA4L_GPU_POOL_MEMPTRS + GTA4L_GPU_MEMPTR_RPTR);
	}
	FlushPoC_DcacheRegion((vm_offset_t)(uintptr_t)(gb.pool +
	    GTA4L_GPU_POOL_RING), GTA4L_GPU_RING_BYTES);
	gb_dsb();
	gb_kgsl_write(GTA4L_A6XX_CP_RB_WPTR, gb.ring.wptr);
}

/* a6xx_idle(): the CP drained the ring, RBBM is idle apart from the CX
 * AHB master, and no hang was detected. */
static int
gb_wait_idle(const char *tag)
{
	uint32_t waited;

	for (waited = 0u; waited <= GB_IDLE_MS; waited++) {
		uint32_t rptr = gb_kgsl(GTA4L_A6XX_CP_RB_RPTR);

		if (rptr == gb.ring.wptr &&
		    (gb_kgsl(GTA4L_A6XX_RBBM_STATUS) &
		    ~GTA4L_A6XX_RBBM_STATUS_CP_AHB_BUSY_CX_MASTER) == 0u &&
		    (gb_kgsl(GTA4L_A6XX_RBBM_INT_0_STATUS) &
		    GTA4L_A6XX_RBBM_INT_HANG_DETECT) == 0u) {
			GB_LOG("g3 %s idle ms=%u rptr=%u shadow=%u", tag, waited,
			    rptr, gb.whereami != 0u ?
			    gb_memptr(GTA4L_GPU_MEMPTR_RPTR) : 0u);
			return 1;
		}
		IOSleep(1);
	}
	gb_dump(tag);
	return 0;
}

static int
gb_hwinit(void)
{
	struct gta4l_gpu_step_result result;
	const struct gta4l_gpu_step *steps;
	size_t count = 0u;
	int status;

	steps = gta4l_gpu_hwinit_program(&count);
	status = gta4l_gpu_run_steps(&gb_mmio, steps, count, &result);
	GB_LOG("g3 hwinit status=%d steps=%u skipped=%u failed=%u bad=%u",
	    status, (unsigned int)result.executed,
	    (unsigned int)result.skipped, (unsigned int)result.failed_index,
	    gb.bad_access);
	return status == GTA4L_GPU_OK && gb.bad_access == 0u;
}

static int
gb_cp_start(void)
{
	if (!gb_hwinit()) {
		return 0;
	}
	gb_kgsl_write64(GTA4L_A6XX_CP_SQE_INSTR_BASE,
	    gb.iova + GTA4L_GPU_POOL_SQE);
	gb_kgsl_write64(GTA4L_A6XX_CP_RB_BASE, gb.iova + GTA4L_GPU_POOL_RING);
	gb_kgsl_write(GTA4L_A6XX_CP_RB_CNTL, GTA4L_GPU_RB_CNTL);
	if (gb.whereami != 0u) {
		gb_kgsl_write64(GTA4L_A6XX_CP_RB_RPTR_ADDR, gb.iova +
		    GTA4L_GPU_POOL_MEMPTRS + GTA4L_GPU_MEMPTR_RPTR);
	}
	gta4l_gpu_ring_init(&gb.ring,
	    (uint32_t *)(void *)(gb.pool + GTA4L_GPU_POOL_RING),
	    GTA4L_GPU_RING_BYTES / 4u);
	gb_kgsl_write(GTA4L_A6XX_CP_SQE_CNTL, 1u);
	GB_LOG("g3 cp sqe=0x%llx rb=0x%llx rb-cntl=%08x",
	    (unsigned long long)(gb.iova + GTA4L_GPU_POOL_SQE),
	    (unsigned long long)(gb.iova + GTA4L_GPU_POOL_RING),
	    GTA4L_GPU_RB_CNTL);
	if (gta4l_gpu_emit_me_init(&gb.ring) != GTA4L_GPU_OK) {
		return 0;
	}
	gb_submit();
	return gb_wait_idle("me-init");
}

/* ---- G3: ZAP ---------------------------------------------------------------- */
#define GB_ZAP_OK 1
#define GB_ZAP_UNSUPPORTED 2
#define GB_ZAP_FAILED 0

static int
gb_zap(void)
{
	struct gta4l_wifi_gpt_partition part;
	struct gta4l_wifi_fat_fs *fat = NULL;
	struct gta4l_wifi_mdt_image *mdt = NULL;
	struct gta4l_wifi_scm_call call;
	const struct gta4l_wifi_firmware_pin *pin;
	uint8_t *meta = NULL;
	uint64_t meta_pa = 0u;
	uintptr_t zap = 0u;
	uint32_t bytes = 0u;
	uint32_t i;
	int result = GB_ZAP_FAILED;
	int status;

	if (!gb_scm_available(GTA4L_WIFI_SCM_SVC_PIL,
	    GTA4L_WIFI_SCM_PAS_IS_SUPPORTED)) {
		GB_LOG("g3 zap pas-info unavailable");
		return GB_ZAP_UNSUPPORTED;
	}
	{
		int64_t st = -1;
		uint64_t res = 0u;

		gta4l_wifi_scm_pas_supported(GTA4L_GPU_PAS_ID, &call);
		(void)gta4l_gpu_scm_invoke(call.function, call.arginfo,
		    call.args, &st, &res);
		GB_LOG("g3 zap pas-supported id=%u status=%d result=0x%llx",
		    GTA4L_GPU_PAS_ID, (int)st, (unsigned long long)res);
		/* MPSS answered 0 here on this TrustZone yet booted through
		 * PAS, so a zero result is logged but not trusted. */
	}
	fat = IOMallocAligned(sizeof(*fat), 4096u);
	mdt = IOMallocAligned(sizeof(*mdt), 4096u);
	meta = IOMallocContiguous(GTA4L_GPU_ZAP_MAX_META, 4096u, &meta_pa);
	if (fat == NULL || mdt == NULL || meta == NULL || meta_pa == 0u) {
		GB_LOG("g3 zap alloc=0");
		goto out;
	}
	status = gta4l_wifi_gpt_find(&gb.io, "apnhlos", &part);
	GB_LOG("g3 zap apnhlos gpt=%d", status);
	if (status == GTA4L_WIFI_OK) {
		uint8_t boot[512];
		uint64_t start = part.first_lba * part.sector_size;
		uint64_t part_bytes = (part.last_lba - part.first_lba + 1u) *
		    part.sector_size;
		uint64_t mount;

		if (gb_fw_read(&gb.fw, start, boot, sizeof(boot)) != 0) {
			GB_LOG("g3 zap apnhlos boot-read=0");
			goto out;
		}
		mount = gta4l_gpu_fat_mount_bytes(boot, part_bytes);
		gb.fat_bound.fw = &gb.fw;
		gb.fat_bound.limit = start + part_bytes;
		gb.fat_io.context = &gb.fat_bound;
		gb.fat_io.bytes = 0u;
		gb.fat_io.read = gb_fat_bounded_read;
		status = gta4l_wifi_fat_mount(&gb.fat_io, start, mount, fat);
		GB_LOG("g3 zap apnhlos part=%llu fat-claim=%llu fat=%d",
		    (unsigned long long)part_bytes,
		    (unsigned long long)mount, status);
	}
	if (status != GTA4L_WIFI_OK) {
		goto out;
	}
	memset(meta, 0, GTA4L_GPU_ZAP_MAX_META);
	pin = gta4l_gpu_firmware_pin_find("a610_zap.mdt");
	status = gta4l_wifi_fat_read_pinned(fat, GTA4L_GPU_ZAP_MDT_PATH, meta,
	    GTA4L_GPU_ZAP_MAX_META, pin, &bytes);
	if (status == GTA4L_WIFI_OK) {
		status = gta4l_wifi_mdt_parse(meta, bytes, mdt);
	}
	GB_LOG("g3 zap mdt status=%d bytes=%u segs=%u span=0x%x reloc=%u",
	    status, bytes, mdt->segment_count, mdt->span, mdt->relocatable);
	if (status != GTA4L_WIFI_OK || mdt->metadata_bytes != bytes ||
	    mdt->span == 0u || mdt->span > GTA4L_GPU_ZAP_SIZE) {
		goto out;
	}
	zap = (uintptr_t)ml_io_map_unmappable(GTA4L_GPU_ZAP_BASE,
	    GTA4L_GPU_ZAP_SIZE, GB_MAP_CACHED);
	if (zap == 0u) {
		GB_LOG("g3 zap map=0");
		goto out;
	}
	FlushPoC_DcacheRegion((vm_offset_t)(uintptr_t)meta,
	    GTA4L_GPU_ZAP_MAX_META);
	gb_dsb();
	gta4l_wifi_scm_pas_init_image(GTA4L_GPU_PAS_ID, meta_pa, &call);
	if (!gb_scm(&call, "zap-pas-init")) {
		goto out;
	}
	if (mdt->relocatable != 0u) {
		gta4l_wifi_scm_pas_mem_setup(GTA4L_GPU_PAS_ID,
		    GTA4L_GPU_ZAP_BASE, mdt->span, &call);
		if (!gb_scm(&call, "zap-pas-mem-setup")) {
			goto out;
		}
	}
	for (i = 0u; i < mdt->segment_count; i++) {
		const struct gta4l_wifi_mdt_segment *seg = &mdt->segments[i];
		uint64_t offset = 0u;
		char path[32];
		uint32_t got = 0u;

		status = gta4l_wifi_mdt_segment_place(mdt, seg->index,
		    GTA4L_GPU_ZAP_BASE, GTA4L_GPU_ZAP_SIZE, &offset);
		if (status != GTA4L_WIFI_OK ||
		    gta4l_gpu_zap_segment_path(seg->index, path,
		    sizeof(path)) != GTA4L_GPU_OK) {
			GB_LOG("g3 zap seg idx=%u place=%d", seg->index, status);
			goto out;
		}
		if (seg->filesz != 0u) {
			pin = gta4l_gpu_firmware_pin_find(path + 6);
			if (pin == NULL || pin->bytes != seg->filesz) {
				GB_LOG("g3 zap seg %s pin=0", path + 6);
				goto out;
			}
			status = gta4l_wifi_fat_read_pinned(fat, path,
			    (uint8_t *)zap + offset, seg->filesz, pin, &got);
			GB_LOG("g3 zap seg %s off=0x%llx got=%u status=%d",
			    path + 6, (unsigned long long)offset, got, status);
			if (status != GTA4L_WIFI_OK) {
				goto out;
			}
		}
		if (seg->memsz > seg->filesz) {
			memset((uint8_t *)zap + offset + seg->filesz, 0,
			    seg->memsz - seg->filesz);
		}
	}
	FlushPoC_DcacheRegion((vm_offset_t)zap, GTA4L_GPU_ZAP_SIZE);
	gb_dsb();
	gta4l_wifi_scm_pas_auth_and_reset(GTA4L_GPU_PAS_ID, &call);
	result = gb_scm(&call, "zap-pas-auth") ? GB_ZAP_OK : GB_ZAP_FAILED;
out:
	if (zap != 0u) {
		ml_io_unmap((vm_offset_t)zap, GTA4L_GPU_ZAP_SIZE);
	}
	if (fat != NULL) {
		IOFreeAligned(fat, sizeof(*fat));
	}
	if (mdt != NULL) {
		IOFreeAligned(mdt, sizeof(*mdt));
	}
	/* The PAS metadata buffer stays allocated: TrustZone owned it. */
	return result;
}

/* ---- G3: fenced submissions ------------------------------------------------ */
static int
gb_fenced(uint32_t seqno, uint32_t value)
{
	uint64_t memptrs = gb.iova + GTA4L_GPU_POOL_MEMPTRS;
	uint32_t waited;
	uint32_t fence = 0u;
	uint32_t test;
	uint32_t reg;

	if (gta4l_gpu_emit_mem_write(&gb.ring, gb.iova + GTA4L_GPU_POOL_TEST,
	    value) != GTA4L_GPU_OK ||
	    gta4l_gpu_emit_reg_to_mem(&gb.ring, GTA4L_A6XX_CP_SCRATCH(7),
	    memptrs + GTA4L_GPU_MEMPTR_REG) != GTA4L_GPU_OK ||
	    gta4l_gpu_emit_fence(&gb.ring, memptrs + GTA4L_GPU_MEMPTR_FENCE,
	    seqno) != GTA4L_GPU_OK) {
		GB_LOG("g3 submit ring-full");
		return 0;
	}
	gb_submit();
	for (waited = 0u; waited <= GB_FENCE_MS; waited++) {
		fence = gb_memptr(GTA4L_GPU_MEMPTR_FENCE);
		if (fence == seqno) {
			break;
		}
		IOSleep(1);
	}
	FlushPoC_DcacheRegion((vm_offset_t)(uintptr_t)(gb.pool +
	    GTA4L_GPU_POOL_TEST), 4096u);
	gb_dsb();
	test = *(volatile uint32_t *)(void *)(gb.pool + GTA4L_GPU_POOL_TEST);
	reg = gb_memptr(GTA4L_GPU_MEMPTR_REG);
	GB_LOG("g3 submit seq=%u fence=%u ms=%u mem=%08x want=%08x reg=%08x "
	    "want=%08x", seqno, fence, waited, test, value, reg,
	    GB_SCRATCH_PATTERN);
	if (fence != seqno || test != value || reg != GB_SCRATCH_PATTERN) {
		gb_dump("submit");
		return 0;
	}
	return 1;
}

/* ---- G3b: 2D engine solid fills ---------------------------------------- */
#define GB_FILL_A_R 0x20u
#define GB_FILL_A_G 0x40u
#define GB_FILL_A_B 0x80u
#define GB_FILL_B_R 0xffu
#define GB_FILL_B_G 0x00u
#define GB_FILL_B_B 0x00u
#define GB_GOP_X 472u
#define GB_GOP_Y 60u
#define GB_GOP_W 256u
#define GB_GOP_H 64u

static uint32_t
gb_bgra(uint32_t r, uint32_t g, uint32_t b)
{
	/* Little-endian word of the bytes B, G, R, A. */
	return b | (g << 8) | (r << 16) | 0xff000000u;
}

static int
gb_wait_fence(uint32_t seqno, uint32_t *waited_ms)
{
	uint32_t waited;

	for (waited = 0u; waited <= GB_FENCE_MS; waited++) {
		if (gb_memptr(GTA4L_GPU_MEMPTR_FENCE) == seqno) {
			*waited_ms = waited;
			return 1;
		}
		IOSleep(1);
	}
	*waited_ms = waited;
	return 0;
}

static int
gb_g3b(void)
{
	uint64_t ts = gb.iova + GTA4L_GPU_POOL_MEMPTRS + 0xc0u;
	uint64_t surface = gb.iova + GTA4L_GPU_POOL_SURFACE;
	uint32_t *pixels = (uint32_t *)(void *)(gb.pool + GTA4L_GPU_POOL_SURFACE);
	uint32_t want_a = gb_bgra(GB_FILL_A_R, GB_FILL_A_G, GB_FILL_A_B);
	uint32_t want_b = gb_bgra(GB_FILL_B_R, GB_FILL_B_G, GB_FILL_B_B);
	uint32_t bad = 0u;
	uint32_t first_bad = 0u;
	uint32_t count_a = 0u;
	uint32_t count_b = 0u;
	uint32_t waited = 0u;
	uint32_t x;
	uint32_t y;
	uintptr_t fb;
	int st;

	for (x = 0u; x < GTA4L_GPU_SURFACE_W * GTA4L_GPU_SURFACE_H; x++) {
		pixels[x] = 0x11111111u;
	}
	FlushPoC_DcacheRegion((vm_offset_t)(uintptr_t)pixels,
	    GTA4L_GPU_SURFACE_PITCH * GTA4L_GPU_SURFACE_H);
	gb_dsb();
	st = gta4l_gpu_emit_2d_init(&gb.ring);
	if (st == GTA4L_GPU_OK) {
		st = gta4l_gpu_emit_2d_fill(&gb.ring, surface,
		    GTA4L_GPU_SURFACE_PITCH, 0u, 0u, GTA4L_GPU_SURFACE_W,
		    GTA4L_GPU_SURFACE_H, GB_FILL_A_R, GB_FILL_A_G, GB_FILL_A_B,
		    0xffu, ts);
	}
	if (st == GTA4L_GPU_OK) {
		st = gta4l_gpu_emit_2d_fill(&gb.ring, surface,
		    GTA4L_GPU_SURFACE_PITCH, 32u, 16u, 64u, 64u, GB_FILL_B_R,
		    GB_FILL_B_G, GB_FILL_B_B, 0xffu, ts);
	}
	if (st == GTA4L_GPU_OK) {
		st = gta4l_gpu_emit_fence(&gb.ring, gb.iova +
		    GTA4L_GPU_POOL_MEMPTRS + GTA4L_GPU_MEMPTR_FENCE, 3u);
	}
	if (st != GTA4L_GPU_OK) {
		GB_LOG("g3b emit status=%d", st);
		return 0;
	}
	gb_submit();
	if (!gb_wait_fence(3u, &waited)) {
		gb_dump("g3b-fill");
		return 0;
	}
	FlushPoC_DcacheRegion((vm_offset_t)(uintptr_t)pixels,
	    GTA4L_GPU_SURFACE_PITCH * GTA4L_GPU_SURFACE_H);
	gb_dsb();
	for (y = 0u; y < GTA4L_GPU_SURFACE_H; y++) {
		for (x = 0u; x < GTA4L_GPU_SURFACE_W; x++) {
			uint32_t got = pixels[y * GTA4L_GPU_SURFACE_W + x];
			int inner = x >= 32u && x < 96u && y >= 16u && y < 80u;
			uint32_t want = inner ? want_b : want_a;

			if (got == want_a) {
				count_a++;
			} else if (got == want_b) {
				count_b++;
			}
			if (got != want && bad++ == 0u) {
				first_bad = (y << 16) | x;
			}
		}
	}
	GB_LOG("g3b surface fence=3 ms=%u a=%u b=%u bad=%u first-bad=%u,%u "
	    "px0=%08x px(40,20)=%08x px(127,127)=%08x", waited, count_a,
	    count_b, bad, first_bad & 0xffffu, first_bad >> 16, pixels[0],
	    pixels[20u * GTA4L_GPU_SURFACE_W + 40u],
	    pixels[GTA4L_GPU_SURFACE_W * GTA4L_GPU_SURFACE_H - 1u]);
	if (bad != 0u) {
		gb_dump("g3b-surface");
		return 0;
	}
	/* A visible rectangle on the GOP framebuffer, read back uncached. */
	st = gta4l_gpu_emit_2d_fill(&gb.ring, GTA4L_GPU_GOP_IOVA,
	    GTA4L_GPU_GOP_PITCH, GB_GOP_X, GB_GOP_Y, GB_GOP_W, GB_GOP_H,
	    0x30u, 0x90u, 0xffu, 0xffu, ts);
	if (st == GTA4L_GPU_OK) {
		st = gta4l_gpu_emit_fence(&gb.ring, gb.iova +
		    GTA4L_GPU_POOL_MEMPTRS + GTA4L_GPU_MEMPTR_FENCE, 4u);
	}
	if (st != GTA4L_GPU_OK) {
		GB_LOG("g3b gop emit status=%d", st);
		return 0;
	}
	gb_submit();
	if (!gb_wait_fence(4u, &waited)) {
		gb_dump("g3b-gop");
		return 0;
	}
	fb = (uintptr_t)ml_io_map_unmappable(GTA4L_GPU_GOP_BASE,
	    GTA4L_GPU_GOP_MAP_BYTES, GB_MAP_IO);
	if (fb == 0u) {
		GB_LOG("g3b gop map=0");
		return 0;
	}
	bad = 0u;
	for (y = GB_GOP_Y; y < GB_GOP_Y + GB_GOP_H; y++) {
		for (x = GB_GOP_X; x < GB_GOP_X + GB_GOP_W; x++) {
			if (gb_rd(fb, y * GTA4L_GPU_GOP_PITCH + x * 4u) !=
			    gb_bgra(0x30u, 0x90u, 0xffu)) {
				bad++;
			}
		}
	}
	GB_LOG("g3b gop fence=4 ms=%u rect=%ux%u@%u,%u bad=%u inside=%08x "
	    "outside=%08x", waited, GB_GOP_W, GB_GOP_H, GB_GOP_X, GB_GOP_Y,
	    bad, gb_rd(fb, GB_GOP_Y * GTA4L_GPU_GOP_PITCH + GB_GOP_X * 4u),
	    gb_rd(fb, (GB_GOP_Y - 1u) * GTA4L_GPU_GOP_PITCH + GB_GOP_X * 4u));
	ml_io_unmap((vm_offset_t)fb, GTA4L_GPU_GOP_MAP_BYTES);
	gb_dump("g3b-final");
	return bad == 0u;
}

static int
gb_g3(void)
{
	int zap;

	if (!gb_fw_open() || !gb_sqe()) {
		return 0;
	}
	FlushPoC_DcacheRegion((vm_offset_t)(uintptr_t)gb.pool,
	    GTA4L_GPU_POOL_BYTES);
	gb_dsb();
	if (!gb_cp_start()) {
		return 0;
	}
	zap = gb_zap();
	if (zap == GB_ZAP_OK) {
		(void)gta4l_gpu_emit_secure_mode(&gb.ring, 0u);
		gb_submit();
		if (!gb_wait_idle("secure-exit")) {
			return 0;
		}
	} else if (zap == GB_ZAP_UNSUPPORTED) {
		/* a6xx hw_init without a ZAP shader. */
		gb_kgsl_write(GTA4L_A6XX_RBBM_SECVID_TRUST_CNTL, 0u);
		GB_LOG("g3 secure-exit direct trust-cntl=%08x",
		    gb_kgsl(GTA4L_A6XX_RBBM_SECVID_TRUST_CNTL));
	} else {
		gb_dump("zap");
		return 0;
	}
	if (!gb_fenced(1u, 0xc0ffee01u) || !gb_fenced(2u, 0xc0ffee02u)) {
		return 0;
	}
	gb_dump("g3-final");
	return 1;
}

/* ---- G4a resident service --------------------------------------------- */
/* After a successful G3b the GPU, its ring and adreno_smmu CB0 stay live and
 * the accelerator's user clients submit through these calls. Every call
 * holds one mutex; BOs are wired contiguous memory mapped into the GPU VA
 * window above the GOP mapping, which is never reused within a boot. */
#define GB_BO_IOVA (GTA4L_GPU_GOP_IOVA + GTA4L_GPU_GOP_MAP_BYTES)
#define GB_BO_LIMIT (GTA4L_GPU_IOVA_BASE + GTA4L_WIFI_SMMU_DMA_MAX_BYTES)
#define GB_BO_MAX 32u
#define GB_SUBMIT_WORDS 16u

struct gb_bo {
	uint64_t iova;
	uint64_t pa;
	uint8_t *kva;
	uint32_t bytes;
	uint32_t owner;
	uint32_t live;
};

static struct {
	lck_grp_t *grp;
	lck_mtx_t *lock;
	uint32_t ready;
	uint32_t seqno;
	uint64_t next_iova;
	uint32_t allocated;
	uint32_t submits;
	struct gb_bo bos[GB_BO_MAX];
} gs;

static int
gb_tlb_sync(void)
{
	uint32_t i;

	FlushPoC_DcacheRegion((vm_offset_t)(uintptr_t)gb.tables_alloc,
	    GB_TABLES_BYTES);
	gb_dsb();
	gb_wr(gb.smmu, gb.cb_base + GTA4L_GPU_CB_TLBIASID, 0u);
	gb_wr(gb.smmu, gb.cb_base + GTA4L_GPU_CB_TLBSYNC, 0u);
	for (i = 0u; i < 1000u; i++) {
		if ((gb_rd(gb.smmu, gb.cb_base + GTA4L_GPU_CB_TLBSTATUS) & 1u) ==
		    0u) {
			return 1;
		}
		IODelay(1u);
	}
	return 0;
}

static void
gb_service_start(uint32_t seqno)
{
	gs.grp = lck_grp_alloc_init("gta4l-gpu", LCK_GRP_ATTR_NULL);
	gs.lock = gs.grp != NULL ? lck_mtx_alloc_init(gs.grp, LCK_ATTR_NULL) :
	    NULL;
	if (gs.lock == NULL) {
		GB_LOG("g4 service lock=0");
		return;
	}
	gs.seqno = seqno;
	gs.next_iova = GB_BO_IOVA;
	gs.ready = 1u;
}

int
gta4l_gpu_service_info(struct gta4l_gpu_service_info *info)
{
	if (info == NULL || gs.ready == 0u) {
		return GTA4L_GPU_INVALID;
	}
	lck_mtx_lock(gs.lock);
	memset(info, 0, sizeof(*info));
	info->chip_id = GTA4L_GPU_CHIP_ID;
	info->gmem_bytes = GTA4L_GPU_GMEM_BYTES;
	info->gmem_iova = GTA4L_GPU_GMEM_VA;
	info->va_base = GB_BO_IOVA;
	info->va_limit = GB_BO_LIMIT;
	info->sqe_version = gb.sqe_version;
	info->gfx3d_hz = GTA4L_GPU_G2_GFX3D_HZ;
	info->completed = gb_memptr(GTA4L_GPU_MEMPTR_FENCE);
	info->submitted = gs.seqno;
	info->allocated = gs.allocated;
	lck_mtx_unlock(gs.lock);
	return GTA4L_GPU_OK;
}

int
gta4l_gpu_bo_alloc(uint32_t bytes, uint32_t owner, uint32_t *handle,
    uint64_t *iova, uint64_t *pa)
{
	uint32_t i;
	uint32_t rounded;
	uint64_t phys = 0u;
	uint8_t *kva;
	int status;

	if (handle == NULL || iova == NULL || pa == NULL || gs.ready == 0u ||
	    bytes == 0u || bytes > GTA4L_GPU_SERVICE_BO_MAX) {
		return GTA4L_GPU_INVALID;
	}
	rounded = (bytes + 0xfffu) & ~0xfffu;
	lck_mtx_lock(gs.lock);
	for (i = 0u; i < GB_BO_MAX && gs.bos[i].live != 0u; i++) {
	}
	if (i == GB_BO_MAX || gs.next_iova + rounded > GB_BO_LIMIT ||
	    gs.allocated + rounded > GTA4L_GPU_SERVICE_BUDGET) {
		lck_mtx_unlock(gs.lock);
		return GTA4L_GPU_INVALID;
	}
	kva = IOMallocContiguous(rounded, 4096u, &phys);
	if (kva == NULL || phys == 0u || (phys & 0xfffu) != 0u) {
		lck_mtx_unlock(gs.lock);
		if (kva != NULL) {
			IOFreeContiguous(kva, rounded);
		}
		return GTA4L_GPU_INVALID;
	}
	memset(kva, 0, rounded);
	FlushPoC_DcacheRegion((vm_offset_t)(uintptr_t)kva, rounded);
	status = gta4l_wifi_smmu_map(
	    (struct gta4l_wifi_smmu_tables *)(void *)gb.tables_alloc,
	    (uint32_t)gs.next_iova, phys, rounded, GTA4L_WIFI_SMMU_DEFAULT_ATTR);
	if (status != GTA4L_WIFI_OK || !gb_tlb_sync()) {
		lck_mtx_unlock(gs.lock);
		GB_LOG("g4 bo map status=%d", status);
		/* A half-made mapping keeps its memory: the GPU may see it. */
		return GTA4L_GPU_INVALID;
	}
	gs.bos[i].iova = gs.next_iova;
	gs.bos[i].pa = phys;
	gs.bos[i].kva = kva;
	gs.bos[i].bytes = rounded;
	gs.bos[i].owner = owner;
	gs.bos[i].live = 1u;
	gs.next_iova += rounded;
	gs.allocated += rounded;
	*handle = i + 1u;
	*iova = gs.bos[i].iova;
	*pa = phys;
	lck_mtx_unlock(gs.lock);
	return GTA4L_GPU_OK;
}

static struct gb_bo *
gb_bo_find(uint32_t handle, uint32_t owner)
{
	if (handle == 0u || handle > GB_BO_MAX || gs.bos[handle - 1u].live == 0u ||
	    gs.bos[handle - 1u].owner != owner) {
		return NULL;
	}
	return &gs.bos[handle - 1u];
}

/* Frees once the GPU has passed every submission made so far; the IOVA
 * range stays retired for the boot. */
int
gta4l_gpu_bo_free(uint32_t handle, uint32_t owner)
{
	struct gb_bo *bo;
	uint32_t waited;
	int status;

	if (gs.ready == 0u) {
		return GTA4L_GPU_INVALID;
	}
	lck_mtx_lock(gs.lock);
	bo = gb_bo_find(handle, owner);
	if (bo == NULL) {
		lck_mtx_unlock(gs.lock);
		return GTA4L_GPU_INVALID;
	}
	for (waited = 0u; waited <= GB_FENCE_MS &&
	    gb_memptr(GTA4L_GPU_MEMPTR_FENCE) != gs.seqno; waited++) {
		IOSleep(1);
	}
	if (gb_memptr(GTA4L_GPU_MEMPTR_FENCE) != gs.seqno) {
		lck_mtx_unlock(gs.lock);
		return GTA4L_GPU_INVALID;
	}
	status = gta4l_gpu_smmu_unmap(
	    (struct gta4l_wifi_smmu_tables *)(void *)gb.tables_alloc,
	    (uint32_t)bo->iova, bo->bytes);
	if (status < 0 || !gb_tlb_sync()) {
		lck_mtx_unlock(gs.lock);
		return GTA4L_GPU_INVALID;
	}
	IOFreeContiguous(bo->kva, bo->bytes);
	gs.allocated -= bo->bytes;
	memset(bo, 0, sizeof(*bo));
	lck_mtx_unlock(gs.lock);
	return GTA4L_GPU_OK;
}

/* Runs dwords of PM4 at offset inside the caller's BO as an indirect
 * buffer, then a CACHE_FLUSH_TS fence. CP_PROTECT (a630_protect) bounds
 * the registers it can reach and adreno_smmu CB0 the memory. */
int
gta4l_gpu_submit(uint32_t handle, uint32_t owner, uint32_t offset,
    uint32_t dwords, uint32_t *seqno)
{
	struct gb_bo *bo;
	uint32_t waited;
	int wrapped;

	if (seqno == NULL || gs.ready == 0u) {
		return GTA4L_GPU_INVALID;
	}
	lck_mtx_lock(gs.lock);
	bo = gb_bo_find(handle, owner);
	if (bo == NULL || (offset & 3u) != 0u || dwords == 0u ||
	    offset > bo->bytes || dwords > (bo->bytes - offset) / 4u) {
		lck_mtx_unlock(gs.lock);
		return GTA4L_GPU_INVALID;
	}
	wrapped = gta4l_gpu_ring_reserve(&gb.ring, GB_SUBMIT_WORDS);
	if (wrapped < 0) {
		lck_mtx_unlock(gs.lock);
		return GTA4L_GPU_INVALID;
	}
	if (wrapped != 0) {
		/* Ring slot 0 is reused only after every earlier submission's
		 * fence has landed, i.e. the CP has read past them. */
		for (waited = 0u; waited <= GB_IDLE_MS &&
		    gb_memptr(GTA4L_GPU_MEMPTR_FENCE) != gs.seqno; waited++) {
			IOSleep(1);
		}
		if (gb_memptr(GTA4L_GPU_MEMPTR_FENCE) != gs.seqno) {
			lck_mtx_unlock(gs.lock);
			gb_dump("g4 wrap");
			return GTA4L_GPU_TIMEOUT;
		}
	}
	gs.seqno++;
	if (gta4l_gpu_emit_indirect(&gb.ring, bo->iova + offset, dwords) !=
	    GTA4L_GPU_OK || gta4l_gpu_emit_fence(&gb.ring, gb.iova +
	    GTA4L_GPU_POOL_MEMPTRS + GTA4L_GPU_MEMPTR_FENCE, gs.seqno) !=
	    GTA4L_GPU_OK) {
		gs.seqno--;
		lck_mtx_unlock(gs.lock);
		return GTA4L_GPU_INVALID;
	}
	gb_submit();
	gs.submits++;
	*seqno = gs.seqno;
	lck_mtx_unlock(gs.lock);
	return GTA4L_GPU_OK;
}

/* Fences complete in order; seqno wraps are not reached in one boot. */
int
gta4l_gpu_wait(uint32_t seqno, uint32_t timeout_ms, uint32_t *completed)
{
	uint32_t waited;
	uint32_t done = 0u;

	if (completed == NULL || gs.ready == 0u || seqno == 0u ||
	    seqno > gs.seqno || timeout_ms > 5000u) {
		return GTA4L_GPU_INVALID;
	}
	for (waited = 0u; waited <= timeout_ms; waited++) {
		done = gb_memptr(GTA4L_GPU_MEMPTR_FENCE);
		if (done >= seqno) {
			break;
		}
		IOSleep(1);
	}
	*completed = done;
	if (done < seqno) {
		gb_dump("g4 wait");
		return GTA4L_GPU_TIMEOUT;
	}
	return GTA4L_GPU_OK;
}

int
gta4l_gpu_bo_phys(uint32_t handle, uint32_t owner, uint64_t *pa,
    uint32_t *bytes)
{
	struct gb_bo *bo;

	if (pa == NULL || bytes == NULL || gs.ready == 0u) {
		return GTA4L_GPU_INVALID;
	}
	lck_mtx_lock(gs.lock);
	bo = gb_bo_find(handle, owner);
	if (bo != NULL) {
		*pa = bo->pa;
		*bytes = bo->bytes;
	}
	lck_mtx_unlock(gs.lock);
	return bo != NULL ? GTA4L_GPU_OK : GTA4L_GPU_INVALID;
}

/* ---- Rung 6: NativeAdreno ------------------------------------------------- */
_Static_assert(GB_ZAP_OK == GTA4L_GPU_NATIVE_ZAP_OK &&
    GB_ZAP_UNSUPPORTED == GTA4L_GPU_NATIVE_ZAP_UNSUPPORTED &&
    GB_ZAP_FAILED == GTA4L_GPU_NATIVE_ZAP_FAILED, "ZAP results");

static int
gb_native_zap(void)
{
	return gb_zap();
}

/* After a GPU reset the CP starts secure again: adreno_zap_shader_load on a
 * later hw_init resumes the loaded ZAP with
 * qcom_scm_set_remote_state(SCM_GPU_ZAP_SHADER_RESUME = 0, 0), SVC_BOOT
 * (0x01) SET_REMOTE_STATE (0x0a), two value arguments. */
static int
gb_native_zap_resume(void)
{
	struct gta4l_wifi_scm_call call;

	memset(&call, 0, sizeof(call));
	call.function = gta4l_wifi_scm_function(GTA4L_WIFI_SCM_OWNER_SIP,
	    0x01u, 0x0au, 0);
	call.arginfo = 2u;
	call.args[0] = 0u;
	call.args[1] = 0u;
	return gb_scm(&call, "zap-resume") ? GB_ZAP_OK : GB_ZAP_FAILED;
}

/* The CP table switch (gta4l-gpu-ttbr-cp=1): as adreno_hw_init does on
 * every hw_init, TZ opens context bank 0's aperture to the CP
 * (qcom_scm_set_gpu_smmu_aperture(0)). gpu2-gpu4 logged it with status 0
 * from the G2 SMMU path; rung 6 asks only when the switch is wanted. */
static int
gb_native_smmu_aperture(uint32_t *x0)
{
	struct gta4l_wifi_scm_call call;
	int64_t status = -1;
	uint64_t result = 0u;
	int ok;

	if (x0 != NULL) {
		*x0 = 0xffffffffu;
	}
	if (!gb_scm_available(GTA4L_GPU_SCM_SVC_MP,
	    GTA4L_GPU_SCM_MP_CP_SMMU_APERTURE)) {
		GB_LOG("tz smmu-aperture unavailable");
		return -1;
	}
	gta4l_gpu_scm_smmu_aperture(0u, &call);
	(void)gta4l_gpu_scm_invoke(call.function, call.arginfo, call.args,
	    &status, &result);
	ok = gta4l_wifi_scm_call_ok(status, result);
	GB_LOG("tz smmu-aperture fn=0x%llx status=%d result=0x%llx ok=%d",
	    (unsigned long long)call.function, (int)status,
	    (unsigned long long)result, ok);
	if (x0 != NULL) {
		*x0 = ok ? 0u : (status != 0 ? (uint32_t)status :
		    ((uint32_t)result != 0u ? (uint32_t)result : 1u));
	}
	return ok ? 1 : 0;
}

/* G2 power is up; NativeAdreno owns adreno_smmu CB0, the ring and the
 * buffers from here (Gta4lGpuNative.cpp). */
static int
gb_native(void)
{
	struct gta4l_gpu_native_io io;
	int status;

	if (!gb_fw_open() || !gb_sqe()) {
		return 0;
	}
	io.kgsl = (volatile uint8_t *)gb.base[GTA4L_GPU_BLOCK_KGSL];
	io.kgsl_bytes = gb.size[GTA4L_GPU_BLOCK_KGSL];
	io.smmu = (volatile uint8_t *)gb.smmu;
	io.smmu_bytes = GTA4L_GPU_SMMU_SIZE;
	io.gpucc = (volatile uint8_t *)gb.base[GTA4L_GPU_BLOCK_GPUCC];
	io.gpucc_bytes = gb.size[GTA4L_GPU_BLOCK_GPUCC];
	io.gcc = (volatile uint8_t *)gb.base[GTA4L_GPU_BLOCK_GCC];
	io.gcc_bytes = gb.size[GTA4L_GPU_BLOCK_GCC];
	io.sqe = gb.sqe_file;
	io.sqe_bytes = gb.sqe_bytes;
	io.hwinit = gb_hwinit;
	io.zap = gb_native_zap;
	io.zap_resume = gb_native_zap_resume;
	io.smmu_aperture = gb_native_smmu_aperture;
	status = gta4l_gpu_native_start(&io);
	GB_LOG("g6 native status=%d", status);
	if (status != 1) {
		gb_dump("g6");
	}
	return status == 1;
}

void
gta4l_gpu_bringup_run(unsigned int mode)
{
	int ok;

	memset(&gb, 0, sizeof(gb));
	gb.mode = mode;
	GB_LOG("g%u start opp=%u gmem=0x%x iova=0x%x", mode,
	    GTA4L_GPU_G2_GFX3D_HZ, GTA4L_GPU_GMEM_BYTES, GTA4L_GPU_IOVA_BASE);
	if (mode == GTA4L_GPU_MODE_NATIVE) {
		ok = gb_map() && gb_power() && gb_native();
		GB_LOG("g%u done ok=%d bad=%u", mode, ok, gb.bad_access);
		return;
	}
	ok = gb_map() && gb_power() && gb_smmu();
	if (ok && mode >= GTA4L_GPU_MODE_G3) {
		ok = gb_g3();
	}
	if (ok && (mode == GTA4L_GPU_MODE_G3B || mode == GTA4L_GPU_MODE_G4)) {
		ok = gb_g3b();
	}
	if (ok && mode == GTA4L_GPU_MODE_G4) {
		gb_service_start(4u);
		ok = gs.ready != 0u && gta4l_gpu_accel_publish() == 0;
		GB_LOG("g4 service ready=%u published=%d", gs.ready, ok);
	}
	GB_LOG("g%u done ok=%d bad=%u", mode, ok, gb.bad_access);
}
