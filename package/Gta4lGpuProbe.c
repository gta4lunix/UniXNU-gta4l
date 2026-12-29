// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * gta4l Adreno 610 GPU G1 read-only power/SMMU/TZ probe.
 *
 * Started once from bsd_init. The 22H390 build defaults to mode 6
 * (NativeAdreno); gta4l-gpu=0 opts out and gta4l-gpu=1|2|3 selects a
 * diagnostic rung. Modes 2 and 3 run this read-only baseline
 * first and then hand over to Gta4lGpuBringup.c. The probe reads the GCC GPU branches, the QFPROM
 * GPU speed-bin fuse and, only while gcc_gpu_cfg_ahb_clk is running, the
 * GPUCC PLL/GDSC/RCG/branch state. adreno_smmu ID/SMR/S2CR/context-bank
 * registers and the Adreno RBBM/CP status registers are read only when the
 * recorded power domains and clocks for that block are already on
 * (Gta4lGpuCore.c access gates). It then asks TrustZone whether PAS is
 * available and supports pas-id 13 (a610_zap).
 *
 * This file makes no MMIO store: no GCC/GPUCC/GDSC/PLL/SMMU/RPM/PON/IMEM/TCSR
 * register is written, no RPM vote is sent, no firmware is read, no ZAP
 * image is loaded or authenticated and no GPU reset is attempted.
 */
#include <sys/types.h>
#include <pexpert/pexpert.h>
#include <machine/machine_routines.h>
#include <kern/thread.h>
#include <kern/debug.h>
#include <string.h>

#include "Gta4lGpuCore.h"
#include "Gta4lGpuNative.h"

#define GTA4L_GPU_ARG "gta4l-gpu"

#ifndef GTA4L_GPU_DEFAULT_MODE
#define GTA4L_GPU_DEFAULT_MODE 0u
#endif

extern void IOSleep(unsigned int milliseconds);
extern void thread_terminate(thread_t thread);
extern void gta4l_log_flush_now(void);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);
extern void ml_io_unmap(vm_offset_t, vm_size_t);

#define GTA4L_GPU_LOG(fmt, ...) do { \
	kprintf("GTA4L-GPU " fmt "\n", ##__VA_ARGS__); \
	gta4l_log_flush_now(); \
} while (0)

/* Device-nGnRE mapping, as the Wi-Fi probe uses for MMIO. */
#define GP_MAP_IO 7u
/* KGSL pages that hold RBBM_INT_0_STATUS/RBBM_STATUS and CP_HW_FAULT/
 * CP_SQE_INSTR_BASE. */
#define GP_KGSL_PROBE_BYTES 0x3000u

void gta4l_gpu_probe_start(void);
/* Gta4lGpuBringup.c: the G2/G3 rungs, which make register writes. */
extern void gta4l_gpu_bringup_run(unsigned int mode);
int gta4l_gpu_scm_invoke(uint64_t function, uint64_t arginfo,
    const uint64_t args[4], int64_t *status, uint64_t *result);

static int gta4l_gpu_probe_ran;

struct gp_smc_result {
	int64_t x0;
	uint64_t x1;
	uint64_t x6;
};

static inline uint32_t
gp_read32(uintptr_t base, uint32_t offset)
{
	return *(volatile uint32_t *)(base + offset);
}

static inline uint64_t
gp_read64(uintptr_t base, uint32_t offset)
{
	uint64_t low = gp_read32(base, offset);
	uint64_t high = gp_read32(base, offset + 4u);

	return low | (high << 32);
}

/* Maps the one 4 KiB page holding a register of a block, reads it and
 * unmaps the page. Used for the sparse GCC and QFPROM registers. */
static int
gp_read_page_reg(uint32_t block, uint32_t offset, uint32_t *value)
{
	uint32_t page = offset & ~(GTA4L_GPU_PAGE - 1u);
	uintptr_t va;

	*value = 0u;
	va = (uintptr_t)ml_io_map_unmappable(block + page, GTA4L_GPU_PAGE,
	    GP_MAP_IO);
	if (va == 0u) {
		return -1;
	}
	*value = gp_read32(va, offset - page);
	ml_io_unmap((vm_offset_t)va, GTA4L_GPU_PAGE);
	return 0;
}

static struct gp_smc_result
gp_smc_once(uint64_t function, uint64_t arginfo, uint64_t a0, uint64_t a1,
    uint64_t a2, uint64_t a3, uint64_t session)
{
	struct gp_smc_result result;

#if defined(__aarch64__)
	{
		register uint64_t x0 __asm__("x0") = function;
		register uint64_t x1 __asm__("x1") = arginfo;
		register uint64_t x2 __asm__("x2") = a0;
		register uint64_t x3 __asm__("x3") = a1;
		register uint64_t x4 __asm__("x4") = a2;
		register uint64_t x5 __asm__("x5") = a3;
		register uint64_t x6 __asm__("x6") = session;
		register uint64_t x7 __asm__("x7") = 0;

		__asm__ volatile("smc #0"
		    : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4),
		    "+r"(x5), "+r"(x6), "+r"(x7)
		    :
		    : "x8", "x9", "x10", "x11", "x12", "x13", "x14",
		    "x15", "x16", "x17", "memory");
		result.x0 = (int64_t)x0;
		result.x1 = x1;
		result.x6 = x6;
	}
#else
	(void)function;
	(void)arginfo;
	(void)a0;
	(void)a1;
	(void)a2;
	(void)a3;
	(void)session;
	result.x0 = -1;
	result.x1 = 0;
	result.x6 = 0;
#endif
	return result;
}

/* Read-only SCM query with the Arm SMCCC interrupted-session resume and the
 * busy pause, matching the hardware-verified Wi-Fi W1 query path. */
static struct gp_smc_result
gp_scm_call(const struct gta4l_gpu_scm_call *call)
{
	struct gp_smc_result result;
	unsigned int busy;

	result.x0 = GTA4L_GPU_SCM_BUSY;
	result.x1 = 0;
	result.x6 = 0;
	for (busy = 0u; busy < 20u; busy++) {
		uint64_t function = call->function;
		uint64_t session = 0;
		unsigned int resumes = 0u;

		for (;;) {
			result = gp_smc_once(function, call->arginfo,
			    call->args[0], call->args[1], call->args[2],
			    call->args[3], session);
			if (result.x0 != GTA4L_GPU_SCM_INTERRUPTED) {
				break;
			}
			if (++resumes > 200000u) {
				break;
			}
			function = (uint64_t)GTA4L_GPU_SCM_INTERRUPTED;
			session = result.x6;
		}
		if (result.x0 != GTA4L_GPU_SCM_BUSY) {
			break;
		}
		IOSleep(30);
	}
	return result;
}

/* Shared SCM entry for the G2/G3 rungs (aperture and PAS calls). */
int
gta4l_gpu_scm_invoke(uint64_t function, uint64_t arginfo,
    const uint64_t args[4], int64_t *status, uint64_t *result)
{
	struct gta4l_gpu_scm_call call;
	struct gp_smc_result out;

	if (args == NULL || status == NULL || result == NULL) {
		return GTA4L_GPU_INVALID;
	}
	call.function = function;
	call.arginfo = arginfo;
	call.args[0] = args[0];
	call.args[1] = args[1];
	call.args[2] = args[2];
	call.args[3] = args[3];
	out = gp_scm_call(&call);
	*status = out.x0;
	*result = out.x1;
	return GTA4L_GPU_OK;
}

static const struct {
	const char *name;
	uint32_t offset;
} gp_gcc_regs[] = {
	{ "gpu-cfg-ahb", GTA4L_GPU_GCC_GPU_CFG_AHB_CBCR },
	{ "gpu-memnoc-gfx", GTA4L_GPU_GCC_GPU_MEMNOC_GFX_CBCR },
	{ "gpu-snoc-dvm-gfx", GTA4L_GPU_GCC_GPU_SNOC_DVM_GFX_CBCR },
	{ "qmip-gpu-cfg-ahb", GTA4L_GPU_GCC_QMIP_GPU_CFG_AHB_CBCR },
	{ "gpu-throttle-core", GTA4L_GPU_GCC_GPU_THROTTLE_CORE_CBCR },
	{ "gpu-iref", GTA4L_GPU_GCC_GPU_IREF_CBCR },
	{ "bimc-gpu-axi", GTA4L_GPU_GCC_BIMC_GPU_AXI_CBCR },
};

static void
gp_probe_gcc(struct gta4l_gpu_power *power)
{
	uint32_t ena = 0u;
	uint32_t ena2 = 0u;
	unsigned int i;

	for (i = 0u; i < sizeof(gp_gcc_regs) / sizeof(gp_gcc_regs[0]); i++) {
		struct gta4l_gpu_branch branch;
		uint32_t value = GTA4L_GPU_CBCR_CLK_OFF;
		int status = gp_read_page_reg(GTA4L_GPU_GCC_BASE,
		    gp_gcc_regs[i].offset, &value);

		if (status != 0) {
			/* Unmapped reads count as off for the gates. */
			value = GTA4L_GPU_CBCR_CLK_OFF;
		}
		gta4l_gpu_branch_decode(value, &branch);
		GTA4L_GPU_LOG("gcc %s off=0x%05x map=%d cbcr=%08x en=%u run=%u "
		    "hwcg=%u", gp_gcc_regs[i].name, gp_gcc_regs[i].offset,
		    status == 0, value, branch.enabled, branch.running,
		    branch.hwcg);
		switch (gp_gcc_regs[i].offset) {
		case GTA4L_GPU_GCC_GPU_CFG_AHB_CBCR:
			power->gcc_cfg_ahb = value;
			break;
		case GTA4L_GPU_GCC_GPU_MEMNOC_GFX_CBCR:
			power->gcc_memnoc_gfx = value;
			break;
		case GTA4L_GPU_GCC_GPU_SNOC_DVM_GFX_CBCR:
			power->gcc_snoc_dvm_gfx = value;
			break;
		case GTA4L_GPU_GCC_BIMC_GPU_AXI_CBCR:
			power->gcc_bimc_gpu_axi = value;
			break;
		default:
			break;
		}
	}
	(void)gp_read_page_reg(GTA4L_GPU_GCC_BASE,
	    GTA4L_GPU_GCC_APCS_CLOCK_BRANCH_ENA, &ena);
	(void)gp_read_page_reg(GTA4L_GPU_GCC_BASE,
	    GTA4L_GPU_GCC_APCS_CLOCK_BRANCH_ENA_2, &ena2);
	GTA4L_GPU_LOG("gcc vote ena=%08x ena2=%08x gpll0=%d gpll0-div=%d "
	    "throttle=%d qmip=%d", ena, ena2,
	    (ena & GTA4L_GPU_GCC_ENA_GPU_GPLL0) != 0u,
	    (ena & GTA4L_GPU_GCC_ENA_GPU_GPLL0_DIV) != 0u,
	    (ena & GTA4L_GPU_GCC_ENA_GPU_THROTTLE_CORE) != 0u,
	    (ena2 & GTA4L_GPU_GCC_ENA2_QMIP_GPU_CFG_AHB) != 0u);
}

/* Published once before the G6 worker starts. Never use the Linux
 * unknown-fuse fallback to authorize a bin-specific frequency. */
uint32_t gta4l_gpu_probe_supported_hw;

static void
gp_probe_qfprom(void)
{
	struct gta4l_gpu_speed speed;
	uint32_t word = 0u;
	int status;

	gta4l_gpu_probe_supported_hw = 0;
	status = gp_read_page_reg(GTA4L_GPU_QFPROM_BASE,
	    GTA4L_GPU_QFPROM_SPEED_WORD, &word);
	if (status != 0) {
		GTA4L_GPU_LOG("qfprom map=0");
		return;
	}
	gta4l_gpu_speed_decode(gta4l_gpu_speed_fuse(word), &speed);
	if (speed.known) gta4l_gpu_probe_supported_hw = speed.supported_hw;
	GTA4L_GPU_LOG("qfprom word@0x%x=%08x fuse=%u bin=%u known=%u "
	    "supp-hw=0x%x opps=%u max-hz=%u", GTA4L_GPU_QFPROM_SPEED_WORD,
	    word, speed.fuse, speed.bin, speed.known, speed.supported_hw,
	    speed.opp_count, speed.max_hz);
}

static void
gp_log_pll(uintptr_t cc, const char *name, uint32_t base,
    struct gta4l_gpu_pll *pll)
{
	uint32_t mode = gp_read32(cc, base + GTA4L_GPU_PLL_MODE);
	uint32_t l = gp_read32(cc, base + GTA4L_GPU_PLL_L_VAL);
	uint32_t alpha = gp_read32(cc, base + GTA4L_GPU_PLL_ALPHA_VAL);
	uint32_t alpha_u = gp_read32(cc, base + GTA4L_GPU_PLL_ALPHA_VAL_U);
	uint32_t user = gp_read32(cc, base + GTA4L_GPU_PLL_USER_CTL);
	uint32_t user_u = gp_read32(cc, base + GTA4L_GPU_PLL_USER_CTL_U);
	uint32_t config = gp_read32(cc, base + GTA4L_GPU_PLL_CONFIG_CTL);
	uint32_t test_u = gp_read32(cc, base + GTA4L_GPU_PLL_TEST_CTL_U);
	uint32_t status = gp_read32(cc, base + GTA4L_GPU_PLL_STATUS);

	gta4l_gpu_pll_decode(mode, l, alpha, alpha_u, user, pll);
	GTA4L_GPU_LOG("gpucc %s mode=%08x l=0x%x alpha=%08x/%02x user=%08x/%08x "
	    "config=%08x test-u=%08x status=%08x lock=%u active=%u run=%u "
	    "vote=%u hz=%llu", name, mode, l, alpha, alpha_u & 0xffu, user,
	    user_u, config, test_u, status, pll->locked, pll->active,
	    pll->running, pll->vote_fsm, (unsigned long long)pll->rate_hz);
}

static const struct {
	const char *name;
	uint32_t offset;
} gp_cc_branches[] = {
	{ "cxo-aon", GTA4L_GPU_CC_CXO_AON_CBCR },
	{ "gx-gfx3d", GTA4L_GPU_CC_GX_GFX3D_CBCR },
	{ "gx-cxo", GTA4L_GPU_CC_GX_CXO_CBCR },
	{ "ahb", GTA4L_GPU_CC_AHB_CBCR },
	{ "crc-ahb", GTA4L_GPU_CC_CRC_AHB_CBCR },
	{ "cx-snoc-dvm", GTA4L_GPU_CC_CX_SNOC_DVM_CBCR },
	{ "sleep", GTA4L_GPU_CC_SLEEP_CBCR },
	{ "cx-gmu", GTA4L_GPU_CC_CX_GMU_CBCR },
	{ "cxo", GTA4L_GPU_CC_CXO_CBCR },
	{ "cx-gfx3d", GTA4L_GPU_CC_CX_GFX3D_CBCR },
	{ "hlos1-vote-smmu", GTA4L_GPU_CC_HLOS1_VOTE_SMMU_CBCR },
};

static void
gp_probe_gpucc(struct gta4l_gpu_power *power)
{
	struct gta4l_gpu_pll pll0;
	struct gta4l_gpu_pll pll1;
	struct gta4l_gpu_gdsc cx;
	struct gta4l_gpu_gdsc gx;
	struct gta4l_gpu_rcg gfx3d;
	struct gta4l_gpu_rcg gmu;
	uint32_t need;
	uintptr_t cc;
	unsigned int i;

	need = gta4l_gpu_gpucc_gate(power->gcc_cfg_ahb);
	if (need != 0u) {
		GTA4L_GPU_LOG("gpucc skipped need=0x%x", need);
		return;
	}
	cc = (uintptr_t)ml_io_map_unmappable(GTA4L_GPU_GPUCC_BASE,
	    GTA4L_GPU_GPUCC_SIZE, GP_MAP_IO);
	if (cc == 0u) {
		GTA4L_GPU_LOG("gpucc map=0");
		return;
	}
	gp_log_pll(cc, "pll0", GTA4L_GPU_CC_PLL0, &pll0);
	gp_log_pll(cc, "pll1", GTA4L_GPU_CC_PLL1, &pll1);

	power->cx_gdscr = gp_read32(cc, GTA4L_GPU_CC_CX_GDSCR);
	power->cx_gds_hw_ctrl = gp_read32(cc, GTA4L_GPU_CC_CX_GDS_HW_CTRL);
	power->gx_gdscr = gp_read32(cc, GTA4L_GPU_CC_GX_GDSCR);
	gta4l_gpu_gdsc_decode(power->cx_gdscr, power->cx_gds_hw_ctrl, &cx);
	gta4l_gpu_gdsc_decode(power->gx_gdscr, power->gx_gdscr, &gx);
	GTA4L_GPU_LOG("gpucc gdsc cx=%08x cx-hw=%08x on=%u collapse=%u hw=%u "
	    "gx=%08x on=%u collapse=%u clamp=%08x gx-bcr=%08x",
	    power->cx_gdscr, power->cx_gds_hw_ctrl, cx.on, cx.sw_collapse,
	    cx.hw_control, power->gx_gdscr, gx.on, gx.sw_collapse,
	    gp_read32(cc, GTA4L_GPU_CC_GX_CLAMP_IO_CTRL),
	    gp_read32(cc, GTA4L_GPU_CC_GX_BCR));

	gta4l_gpu_gfx3d_rcg_decode(
	    gp_read32(cc, GTA4L_GPU_CC_GX_GFX3D_CMD_RCGR),
	    gp_read32(cc, GTA4L_GPU_CC_GX_GFX3D_CMD_RCGR + GTA4L_GPU_RCG_CFG),
	    pll0.running ? pll0.rate_hz : 0u,
	    pll1.running ? pll1.rate_hz : 0u, &gfx3d);
	gta4l_gpu_gmu_rcg_decode(
	    gp_read32(cc, GTA4L_GPU_CC_GMU_CMD_RCGR),
	    gp_read32(cc, GTA4L_GPU_CC_GMU_CMD_RCGR + GTA4L_GPU_RCG_CFG),
	    pll0.running ? pll0.rate_hz : 0u,
	    pll1.running ? pll1.rate_hz : 0u, &gmu);
	GTA4L_GPU_LOG("gpucc rcg gfx3d on=%u src=%u div=%u hz=%llu "
	    "gmu on=%u src=%u div=%u hz=%llu", gfx3d.root_on, gfx3d.src,
	    gfx3d.div_raw, (unsigned long long)gfx3d.rate_hz, gmu.root_on,
	    gmu.src, gmu.div_raw, (unsigned long long)gmu.rate_hz);

	for (i = 0u; i < sizeof(gp_cc_branches) / sizeof(gp_cc_branches[0]);
	    i++) {
		struct gta4l_gpu_branch branch;
		uint32_t value = gp_read32(cc, gp_cc_branches[i].offset);

		gta4l_gpu_branch_decode(value, &branch);
		GTA4L_GPU_LOG("gpucc %s off=0x%04x cbcr=%08x en=%u run=%u "
		    "hwcg=%u core=%u periph=%u", gp_cc_branches[i].name,
		    gp_cc_branches[i].offset, value, branch.enabled,
		    branch.running, branch.hwcg, branch.force_core,
		    branch.force_periph);
		switch (gp_cc_branches[i].offset) {
		case GTA4L_GPU_CC_AHB_CBCR:
			power->cc_ahb = value;
			break;
		case GTA4L_GPU_CC_HLOS1_VOTE_SMMU_CBCR:
			power->cc_smmu_vote = value;
			break;
		case GTA4L_GPU_CC_GX_GFX3D_CBCR:
			power->cc_gx_gfx3d = value;
			break;
		case GTA4L_GPU_CC_CX_GFX3D_CBCR:
			power->cc_cx_gfx3d = value;
			break;
		case GTA4L_GPU_CC_CX_GMU_CBCR:
			power->cc_cx_gmu = value;
			break;
		case GTA4L_GPU_CC_CXO_CBCR:
			power->cc_cxo = value;
			break;
		default:
			break;
		}
	}
	power->gpucc_valid = 1u;
	ml_io_unmap((vm_offset_t)cc, GTA4L_GPU_GPUCC_SIZE);
}

static void
gp_log_cb(uintptr_t smmu, const struct gta4l_gpu_smmu_id *id, uint32_t cb)
{
	uint32_t base = gta4l_gpu_smmu_cb_base(id, cb);

	if (base == 0u) {
		return;
	}
	GTA4L_GPU_LOG("smmu-cb cb=%u cbar=%08x cba2r=%08x sctlr=%08x "
	    "tcr=%08x tcr2=%08x mair0=%08x cidr=%08x fsr=%08x fsynr0=%08x "
	    "ttbr0=0x%llx ttbr1=0x%llx far=0x%llx", cb,
	    gp_read32(smmu, id->gr1_offset + GTA4L_GPU_SMMU_GR1_CBAR(cb)),
	    gp_read32(smmu, id->gr1_offset + GTA4L_GPU_SMMU_GR1_CBA2R(cb)),
	    gp_read32(smmu, base + GTA4L_GPU_SMMU_CB_SCTLR),
	    gp_read32(smmu, base + GTA4L_GPU_SMMU_CB_TCR),
	    gp_read32(smmu, base + GTA4L_GPU_SMMU_CB_TCR2),
	    gp_read32(smmu, base + GTA4L_GPU_SMMU_CB_MAIR0),
	    gp_read32(smmu, base + GTA4L_GPU_SMMU_CB_CONTEXTIDR),
	    gp_read32(smmu, base + GTA4L_GPU_SMMU_CB_FSR),
	    gp_read32(smmu, base + GTA4L_GPU_SMMU_CB_FSYNR0),
	    (unsigned long long)gp_read64(smmu, base + GTA4L_GPU_SMMU_CB_TTBR0),
	    (unsigned long long)gp_read64(smmu, base + GTA4L_GPU_SMMU_CB_TTBR1),
	    (unsigned long long)gp_read64(smmu, base + GTA4L_GPU_SMMU_CB_FAR));
}

static void
gp_probe_smmu(const struct gta4l_gpu_power *power)
{
	struct gta4l_gpu_smmu_id id;
	uint32_t id0;
	uint32_t id1;
	uint32_t id2;
	uint32_t need;
	uint32_t valid = 0u;
	uint32_t matches = 0u;
	uint32_t i;
	uintptr_t smmu;
	int status;

	need = gta4l_gpu_smmu_gate(power);
	if (need != 0u) {
		GTA4L_GPU_LOG("smmu skipped need=0x%x", need);
		return;
	}
	smmu = (uintptr_t)ml_io_map_unmappable(GTA4L_GPU_SMMU_BASE,
	    GTA4L_GPU_SMMU_SIZE, GP_MAP_IO);
	if (smmu == 0u) {
		GTA4L_GPU_LOG("smmu map=0");
		return;
	}
	id0 = gp_read32(smmu, GTA4L_GPU_SMMU_REG_ID0);
	id1 = gp_read32(smmu, GTA4L_GPU_SMMU_REG_ID1);
	id2 = gp_read32(smmu, GTA4L_GPU_SMMU_REG_ID2);
	GTA4L_GPU_LOG("smmu-hdr scr0=%08x id0=%08x id1=%08x id2=%08x "
	    "id7=%08x gfsr=%08x gfsynr0=%08x",
	    gp_read32(smmu, GTA4L_GPU_SMMU_REG_SCR0), id0, id1, id2,
	    gp_read32(smmu, GTA4L_GPU_SMMU_REG_ID7),
	    gp_read32(smmu, GTA4L_GPU_SMMU_REG_GFSR),
	    gp_read32(smmu, GTA4L_GPU_SMMU_REG_GFSYNR0));
	status = gta4l_gpu_smmu_decode(id0, id1, id2, GTA4L_GPU_SMMU_SIZE,
	    &id);
	GTA4L_GPU_LOG("smmu-layout status=%d valid=%u smr=%u cb=%u s2cb=%u "
	    "irpt=%u pgshift=%u numpage=%u ias=%u oas=%u ubs=%u s1=%u s2=%u "
	    "4k=%u exids=%u", status, id.layout_valid, id.nsmrg, id.numcb,
	    id.nums2cb, id.numirpt, id.pgshift, id.numpage, id.ias_bits,
	    id.oas_bits, id.ubs_bits, id.s1ts, id.s2ts, id.ptfs_4k, id.exids);
	if (status == GTA4L_GPU_OK) {
		for (i = 0u; i < id.nsmrg; i++) {
			uint32_t smr = gp_read32(smmu,
			    GTA4L_GPU_SMMU_REG_SMR(i));
			uint32_t s2cr = gp_read32(smmu,
			    GTA4L_GPU_SMMU_REG_S2CR(i));
			struct gta4l_gpu_smmu_s2cr decoded;
			int sid0 = gta4l_gpu_smmu_smr_matches(smr, s2cr,
			    id.exids, GTA4L_GPU_SMMU_SID);
			int sid1 = gta4l_gpu_smmu_smr_matches(smr, s2cr,
			    id.exids, GTA4L_GPU_SMMU_SID | GTA4L_GPU_SMMU_SID_MASK);

			if (id.exids != 0u ?
			    (s2cr & GTA4L_GPU_SMMU_S2CR_EXIDVALID) != 0u :
			    (smr & GTA4L_GPU_SMMU_SMR_VALID) != 0u) {
				valid++;
			}
			if (!sid0 && !sid1) {
				continue;
			}
			matches++;
			gta4l_gpu_smmu_s2cr_decode(s2cr, &decoded);
			GTA4L_GPU_LOG("smmu-match index=%u smr=%08x s2cr=%08x "
			    "sid0=%d sid1=%d type=%u cb=%u", i, smr, s2cr,
			    sid0, sid1, decoded.type, decoded.cbndx);
			if (decoded.type == 0u) {
				gp_log_cb(smmu, &id, decoded.cbndx);
			}
		}
		/* CB0 is the context bank CP_SMMU_TABLE_UPDATE switches. */
		if (matches == 0u) {
			gp_log_cb(smmu, &id, 0u);
		}
	}
	GTA4L_GPU_LOG("smmu-scan valid=%u matches=%u", valid, matches);
	ml_io_unmap((vm_offset_t)smmu, GTA4L_GPU_SMMU_SIZE);
}

static void
gp_probe_core(const struct gta4l_gpu_power *power)
{
	uint32_t need = gta4l_gpu_core_gate(power);
	uintptr_t kgsl;

	if (need != 0u) {
		GTA4L_GPU_LOG("core skipped need=0x%x", need);
		return;
	}
	kgsl = (uintptr_t)ml_io_map_unmappable(GTA4L_GPU_KGSL_BASE,
	    GP_KGSL_PROBE_BYTES, GP_MAP_IO);
	if (kgsl == 0u) {
		GTA4L_GPU_LOG("core map=0");
		return;
	}
	GTA4L_GPU_LOG("core rbbm-status=%08x rbbm-int0=%08x cp-hw-fault=%08x "
	    "sqe-base=0x%llx",
	    gp_read32(kgsl, GTA4L_GPU_REG_RBBM_STATUS),
	    gp_read32(kgsl, GTA4L_GPU_REG_RBBM_INT_0_STATUS),
	    gp_read32(kgsl, GTA4L_GPU_REG_CP_HW_FAULT),
	    (unsigned long long)gp_read64(kgsl,
	    GTA4L_GPU_REG_CP_SQE_INSTR_BASE));
	ml_io_unmap((vm_offset_t)kgsl, GP_KGSL_PROBE_BYTES);
}

static void
gp_probe_scm(void)
{
	struct gta4l_gpu_scm_call call;
	struct gp_smc_result result;
	int available;

	gta4l_gpu_scm_is_call_available(GTA4L_GPU_SCM_SVC_PIL,
	    GTA4L_GPU_SCM_PAS_IS_SUPPORTED, &call);
	result = gp_scm_call(&call);
	available = gta4l_gpu_scm_result_supported(result.x0, result.x1);
	GTA4L_GPU_LOG("tz info-pil-supported fn=0x%llx arg=0x%llx status=%d "
	    "result=0x%llx avail=%d", (unsigned long long)call.function,
	    (unsigned long long)call.args[0], (int)result.x0,
	    (unsigned long long)result.x1, available);
	if (available == 0) {
		GTA4L_GPU_LOG("tz pas-supported id=%u skipped=info-unavailable",
		    GTA4L_GPU_PAS_ID);
		return;
	}
	gta4l_gpu_scm_pas_supported(GTA4L_GPU_PAS_ID, &call);
	result = gp_scm_call(&call);
	GTA4L_GPU_LOG("tz pas-supported id=%u fn=0x%llx status=%d "
	    "result=0x%llx supported=%d", GTA4L_GPU_PAS_ID,
	    (unsigned long long)call.function, (int)result.x0,
	    (unsigned long long)result.x1,
	    gta4l_gpu_scm_result_supported(result.x0, result.x1));
}

static void
gp_thread(void *parameter, wait_result_t wait)
{
	struct gta4l_gpu_power power;
	unsigned int mode = (unsigned int)(uintptr_t)parameter;

	(void)wait;
	memset(&power, 0, sizeof(power));
	GTA4L_GPU_LOG("start mode=%u probe=g1-readonly chip=0x%08x "
	    "zap=0x%08x+0x%x pas=%u", mode, GTA4L_GPU_CHIP_ID,
	    GTA4L_GPU_ZAP_BASE, GTA4L_GPU_ZAP_SIZE, GTA4L_GPU_PAS_ID);
	gp_probe_gcc(&power);
	gp_probe_qfprom();
	gp_probe_gpucc(&power);
	gp_probe_smmu(&power);
	gp_probe_core(&power);
	gp_probe_scm();
	if (mode == GTA4L_GPU_MODE_G1) {
		GTA4L_GPU_LOG("done gcc-write=0 gpucc-write=0 smmu-write=0 "
		    "rpm-write=0 zap-load=0");
	} else {
		/* G2/G3 start from the logged read-only baseline. */
		GTA4L_GPU_LOG("g1 baseline done; handing over to g%u", mode);
		gta4l_gpu_bringup_run(mode);
	}
	thread_terminate(current_thread());
}

/* Rung 6 without libGta4lNativeAdreno.a (Gta4lGpuNative.cpp): unavailable.
 * The archive's strong definition replaces this one at link time. */
__attribute__((weak)) int
gta4l_gpu_native_start(const struct gta4l_gpu_native_io *io)
{
	(void)io;
	return -1;
}

void
gta4l_gpu_probe_start(void)
{
	unsigned int mode = GTA4L_GPU_DEFAULT_MODE;
	thread_t thread;

	if (gta4l_gpu_probe_ran != 0) {
		return;
	}
	(void)PE_parse_boot_argn(GTA4L_GPU_ARG, &mode, sizeof(mode));
	if (mode == GTA4L_GPU_MODE_OFF) {
		return;
	}
	if (!gta4l_gpu_mode_supported(mode)) {
		GTA4L_GPU_LOG("unsupported mode=%u", mode);
		return;
	}
	gta4l_gpu_probe_ran = 1;
	if (kernel_thread_start(gp_thread, (void *)(uintptr_t)mode,
	    &thread) != KERN_SUCCESS) {
		GTA4L_GPU_LOG("thread=0");
		return;
	}
	thread_deallocate(thread);
}
