/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host tests for the gta4l Adreno 610 G2/G3 hardware programs: the step
 * interpreter, the power-up program against a GCC/GPUCC model that
 * enforces the Linux ordering rules, the A610 hw_init table, PM4
 * encoders, SMMU selection, SCM encodings and firmware helpers. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "Gta4lGpuHw.h"

static unsigned checks;
#define CHECK(x) do { \
	if (!(x)) { \
		fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); \
		exit(1); \
	} \
	checks++; \
} while (0)
#define CHECK_EQ(a, b) do { \
	unsigned long long ca_ = (unsigned long long)(a); \
	unsigned long long cb_ = (unsigned long long)(b); \
	if (ca_ != cb_) { \
		fprintf(stderr, "%s:%d: %s != %s (0x%llx != 0x%llx)\n", \
		    __FILE__, __LINE__, #a, #b, ca_, cb_); \
		exit(1); \
	} \
	checks++; \
} while (0)

/* ---- GCC/GPUCC hardware model ------------------------------------------ */
#define GCC_WORDS (GTA4L_GPU_GCC_SIZE / 4u)
#define CC_WORDS (GTA4L_GPU_GPUCC_SIZE / 4u)

struct model {
	uint32_t gcc[GCC_WORDS];
	uint32_t cc[CC_WORDS];
	uint32_t kgsl_accesses;
	uint32_t gx_never_on;
	uint32_t writes;
	uint64_t delay_us;
	const char *violation;
	uint32_t pll1_locked_l;
	uint32_t pll1_locked_alpha;
	uint32_t pll1_locked_config;
	uint32_t gfx3d_cfg_at_update;
	uint32_t gmu_cfg_at_update;
	uint32_t gx_reset_pulsed;
};

static void
violate(struct model *m, const char *why)
{
	if (m->violation == NULL) {
		m->violation = why;
	}
}

static int
on(uint32_t cbcr)
{
	return (cbcr & GTA4L_GPU_CBCR_ENABLE) != 0u;
}

static void
model_status(struct model *m)
{
	static const uint32_t gcc_branches[] = {
		GTA4L_GPU_GCC_GPU_CFG_AHB_CBCR,
		GTA4L_GPU_GCC_GPU_MEMNOC_GFX_CBCR,
		GTA4L_GPU_GCC_GPU_SNOC_DVM_GFX_CBCR,
		GTA4L_GPU_GCC_BIMC_GPU_AXI_CBCR,
	};
	static const uint32_t cc_branches[] = {
		GTA4L_GPU_CC_CXO_AON_CBCR, GTA4L_GPU_CC_GX_GFX3D_CBCR,
		GTA4L_GPU_CC_GX_CXO_CBCR, GTA4L_GPU_CC_AHB_CBCR,
		GTA4L_GPU_CC_CX_SNOC_DVM_CBCR, GTA4L_GPU_CC_SLEEP_CBCR,
		GTA4L_GPU_CC_CX_GMU_CBCR, GTA4L_GPU_CC_CXO_CBCR,
		GTA4L_GPU_CC_CX_GFX3D_CBCR, GTA4L_GPU_CC_HLOS1_VOTE_SMMU_CBCR,
	};
	size_t i;

	for (i = 0u; i < sizeof(gcc_branches) / sizeof(gcc_branches[0]); i++) {
		uint32_t *r = &m->gcc[gcc_branches[i] / 4u];
		int running = on(*r);

		/* Hardware run gpu1: the GPU NoC/BIMC branches stay CLK_OFF
		 * while GPU_CX_GDSC is collapsed. */
		if (gcc_branches[i] != GTA4L_GPU_GCC_GPU_CFG_AHB_CBCR) {
			running = running &&
			    (m->cc[GTA4L_GPU_CC_CX_GDS_HW_CTRL / 4u] &
			    GTA4L_GPU_GDSC_PWR_ON) != 0u;
		}
		*r = running ? (*r & ~GTA4L_GPU_CBCR_CLK_OFF) :
		    (*r | GTA4L_GPU_CBCR_CLK_OFF);
	}
	for (i = 0u; i < sizeof(cc_branches) / sizeof(cc_branches[0]); i++) {
		uint32_t *r = &m->cc[cc_branches[i] / 4u];
		int running = on(*r);

		/* GX branches only run with GX powered. */
		if (cc_branches[i] == GTA4L_GPU_CC_GX_GFX3D_CBCR ||
		    cc_branches[i] == GTA4L_GPU_CC_GX_CXO_CBCR) {
			running = running && (m->cc[GTA4L_GPU_CC_GX_GDSCR / 4u] &
			    GTA4L_GPU_GDSC_PWR_ON) != 0u;
		}
		*r = running ? (*r & ~GTA4L_GPU_CBCR_CLK_OFF) :
		    (*r | GTA4L_GPU_CBCR_CLK_OFF);
	}
}

static uint32_t
model_read(void *context, uint32_t block, uint32_t offset)
{
	struct model *m = context;

	if (block == GTA4L_GPU_BLOCK_GCC) {
		if (offset >= GTA4L_GPU_GCC_SIZE) {
			violate(m, "gcc read out of range");
			return 0u;
		}
		return m->gcc[offset / 4u];
	}
	if (block == GTA4L_GPU_BLOCK_GPUCC) {
		if (!on(m->gcc[GTA4L_GPU_GCC_GPU_CFG_AHB_CBCR / 4u])) {
			violate(m, "gpucc read with gcc_gpu_cfg_ahb off");
		}
		if (offset >= GTA4L_GPU_GPUCC_SIZE) {
			violate(m, "gpucc read out of range");
			return 0u;
		}
		return m->cc[offset / 4u];
	}
	m->kgsl_accesses++;
	return 0u;
}

static void
model_write(void *context, uint32_t block, uint32_t offset, uint32_t value)
{
	struct model *m = context;
	uint32_t *cc = m->cc;

	m->writes++;
	if (block == GTA4L_GPU_BLOCK_GCC) {
		if (offset >= GTA4L_GPU_GCC_SIZE) {
			violate(m, "gcc write out of range");
			return;
		}
		m->gcc[offset / 4u] = value;
		model_status(m);
		return;
	}
	if (block != GTA4L_GPU_BLOCK_GPUCC) {
		m->kgsl_accesses++;
		return;
	}
	if (!on(m->gcc[GTA4L_GPU_GCC_GPU_CFG_AHB_CBCR / 4u])) {
		violate(m, "gpucc write with gcc_gpu_cfg_ahb off");
	}
	if (offset >= GTA4L_GPU_GPUCC_SIZE) {
		violate(m, "gpucc write out of range");
		return;
	}
	switch (offset) {
	case GTA4L_GPU_CC_CX_GDSCR:
		cc[offset / 4u] = value;
		if ((value & GTA4L_GPU_GDSC_SW_COLLAPSE) == 0u) {
			if ((value & GTA4L_GPU_GDSC_HW_CONTROL) != 0u) {
				violate(m, "cx gdsc enabled in hw control");
			}
			cc[GTA4L_GPU_CC_CX_GDS_HW_CTRL / 4u] |=
			    GTA4L_GPU_GDSC_PWR_ON;
		}
		break;
	case GTA4L_GPU_CC_GX_GDSCR:
		cc[offset / 4u] = value & ~GTA4L_GPU_GDSC_PWR_ON;
		if ((value & GTA4L_GPU_GDSC_SW_COLLAPSE) == 0u) {
			if ((cc[GTA4L_GPU_CC_CX_GDS_HW_CTRL / 4u] &
			    GTA4L_GPU_GDSC_PWR_ON) == 0u) {
				violate(m, "gx gdsc before cx gdsc");
			}
			if ((cc[GTA4L_GPU_CC_GX_CLAMP_IO_CTRL / 4u] & 1u) != 0u) {
				violate(m, "gx gdsc with clamp asserted");
			}
			if ((cc[GTA4L_GPU_CC_GX_BCR / 4u] & 1u) != 0u) {
				violate(m, "gx gdsc in reset");
			}
			if (!m->gx_reset_pulsed) {
				violate(m, "gx gdsc without reset pulse");
			}
			if (!m->gx_never_on) {
				cc[offset / 4u] |= GTA4L_GPU_GDSC_PWR_ON;
			}
		}
		break;
	case GTA4L_GPU_CC_GX_BCR:
		if ((cc[offset / 4u] & 1u) != 0u && (value & 1u) == 0u) {
			m->gx_reset_pulsed = 1u;
		}
		cc[offset / 4u] = value;
		break;
	case GTA4L_GPU_CC_PLL1 + GTA4L_GPU_PLL_MODE:
		cc[offset / 4u] = value & ~GTA4L_GPU_PLL_MODE_LOCK_DET;
		if ((value & GTA4L_GPU_PLL_MODE_RESET_N) != 0u) {
			if ((value & GTA4L_GPU_PLL_MODE_BYPASSNL) == 0u) {
				violate(m, "pll1 reset released in bypass");
			}
			m->pll1_locked_l = cc[(GTA4L_GPU_CC_PLL1 +
			    GTA4L_GPU_PLL_L_VAL) / 4u];
			m->pll1_locked_alpha = cc[(GTA4L_GPU_CC_PLL1 +
			    GTA4L_GPU_PLL_ALPHA_VAL) / 4u];
			m->pll1_locked_config = cc[(GTA4L_GPU_CC_PLL1 +
			    GTA4L_GPU_PLL_CONFIG_CTL) / 4u];
			if (m->pll1_locked_l != 0u) {
				cc[offset / 4u] |= GTA4L_GPU_PLL_MODE_LOCK_DET;
			}
		}
		if ((value & GTA4L_GPU_PLL_MODE_OUTCTRL) != 0u &&
		    (cc[offset / 4u] & GTA4L_GPU_PLL_MODE_LOCK_DET) == 0u) {
			violate(m, "pll1 output before lock");
		}
		break;
	case GTA4L_GPU_CC_GX_GFX3D_CMD_RCGR:
	case GTA4L_GPU_CC_GMU_CMD_RCGR:
		if ((value & GTA4L_GPU_RCG_CMD_UPDATE) != 0u) {
			if (offset == GTA4L_GPU_CC_GX_GFX3D_CMD_RCGR) {
				m->gfx3d_cfg_at_update = cc[(offset +
				    GTA4L_GPU_RCG_CFG) / 4u];
				if ((cc[(GTA4L_GPU_CC_PLL1 +
				    GTA4L_GPU_PLL_MODE) / 4u] &
				    GTA4L_GPU_PLL_MODE_OUTCTRL) == 0u) {
					violate(m, "gfx3d switched to a stopped "
					    "pll1");
				}
			} else {
				m->gmu_cfg_at_update = cc[(offset +
				    GTA4L_GPU_RCG_CFG) / 4u];
				if ((m->gcc[GTA4L_GPU_GCC_APCS_CLOCK_BRANCH_ENA /
				    4u] & GTA4L_GPU_GCC_ENA_GPU_GPLL0) == 0u) {
					violate(m, "gmu rcg without gpll0 vote");
				}
			}
		}
		cc[offset / 4u] = value & ~GTA4L_GPU_RCG_CMD_UPDATE;
		break;
	case GTA4L_GPU_CC_GX_GFX3D_CBCR:
		if (on(value) && !on(cc[offset / 4u])) {
			if (m->gfx3d_cfg_at_update != GTA4L_GPU_G2_GFX3D_CFG) {
				violate(m, "gfx3d branch before rcg");
			}
			if ((cc[GTA4L_GPU_CC_GX_GDSCR / 4u] &
			    GTA4L_GPU_GDSC_PWR_ON) == 0u) {
				violate(m, "gfx3d branch with gx off");
			}
		}
		cc[offset / 4u] = value;
		break;
	case GTA4L_GPU_CC_CX_GMU_CBCR:
		if (on(value) && !on(cc[offset / 4u]) &&
		    m->gmu_cfg_at_update != GTA4L_GPU_G2_GMU_CFG) {
			violate(m, "cx gmu branch before rcg");
		}
		cc[offset / 4u] = value;
		break;
	case GTA4L_GPU_CC_AHB_CBCR:
	case GTA4L_GPU_CC_CXO_CBCR:
	case GTA4L_GPU_CC_HLOS1_VOTE_SMMU_CBCR:
		if (on(value) && (cc[GTA4L_GPU_CC_CX_GDS_HW_CTRL / 4u] &
		    GTA4L_GPU_GDSC_PWR_ON) == 0u) {
			violate(m, "cx clock before cx gdsc");
		}
		cc[offset / 4u] = value;
		break;
	default:
		cc[offset / 4u] = value;
		break;
	}
	model_status(m);
}

static void
model_delay(void *context, uint32_t us)
{
	((struct model *)context)->delay_us += us;
}

static void
model_reset(struct model *m)
{
	memset(m, 0, sizeof(*m));
	/* Boot state: AHB on, everything else off, GDSCs collapsed. */
	m->gcc[GTA4L_GPU_GCC_GPU_CFG_AHB_CBCR / 4u] = 0x1u;
	m->cc[GTA4L_GPU_CC_CX_GDSCR / 4u] = 0x00222001u;
	m->cc[GTA4L_GPU_CC_GX_GDSCR / 4u] = 0x00222001u;
	m->cc[GTA4L_GPU_CC_GX_CLAMP_IO_CTRL / 4u] = 0x1u;
	model_status(m);
}

static struct gta4l_gpu_mmio
model_mmio_for(struct model *m)
{
	struct gta4l_gpu_mmio mmio = { m, model_read, model_write,
	    model_delay };

	return mmio;
}

static void
test_interpreter(void)
{
	struct model m;
	struct gta4l_gpu_mmio mmio;
	struct gta4l_gpu_step_result r;
	const struct gta4l_gpu_step skip[] = {
		{ GTA4L_GPU_OP_SKIP_IF, GTA4L_GPU_BLOCK_GCC, 0, 0x10u, 0xffu,
		    0x5u, 2u, "skip" },
		{ GTA4L_GPU_OP_WRITE, GTA4L_GPU_BLOCK_GCC, 0, 0x14u, 0u, 1u, 0u,
		    "a" },
		{ GTA4L_GPU_OP_WRITE, GTA4L_GPU_BLOCK_GCC, 0, 0x18u, 0u, 1u, 0u,
		    "b" },
		{ GTA4L_GPU_OP_RMW, GTA4L_GPU_BLOCK_GCC, 0, 0x1cu, 0x0fu, 0x3u,
		    0u, "c" },
		{ GTA4L_GPU_OP_DELAY, 0, 0, 0u, 0u, 0u, 7u, "d" },
		{ GTA4L_GPU_OP_END, 0, 0, 0u, 0u, 0u, 0u, "end" },
		{ GTA4L_GPU_OP_WRITE, GTA4L_GPU_BLOCK_GCC, 0, 0x20u, 0u, 1u, 0u,
		    "after-end" },
	};
	const struct gta4l_gpu_step poll[] = {
		{ GTA4L_GPU_OP_POLL, GTA4L_GPU_BLOCK_GCC, 0, 0x24u, 1u, 1u, 50u,
		    "poll" },
	};
	const struct gta4l_gpu_step bad[] = {
		{ GTA4L_GPU_OP_WRITE, 9, 0, 0u, 0u, 0u, 0u, "bad-block" },
	};
	const struct gta4l_gpu_step unaligned[] = {
		{ GTA4L_GPU_OP_WRITE, GTA4L_GPU_BLOCK_GCC, 0, 2u, 0u, 0u, 0u,
		    "unaligned" },
	};
	const struct gta4l_gpu_step overskip[] = {
		{ GTA4L_GPU_OP_SKIP_IF, GTA4L_GPU_BLOCK_GCC, 0, 0x10u, 0u, 0u, 5u,
		    "overskip" },
	};

	model_reset(&m);
	mmio = model_mmio_for(&m);
	m.gcc[0x10u / 4u] = 0x105u;
	m.gcc[0x1cu / 4u] = 0xf0u | 0xcu;
	CHECK_EQ(gta4l_gpu_run_steps(&mmio, skip, 7u, &r), GTA4L_GPU_OK);
	CHECK_EQ(m.gcc[0x14u / 4u], 0u);
	CHECK_EQ(m.gcc[0x18u / 4u], 0u);
	CHECK_EQ(m.gcc[0x1cu / 4u], 0xf3u);
	CHECK_EQ(m.gcc[0x20u / 4u], 0u);
	CHECK_EQ(r.skipped, 2u);
	CHECK_EQ(r.executed, 3u);
	CHECK_EQ(m.delay_us, 7u);
	m.gcc[0x10u / 4u] = 0u;
	CHECK_EQ(gta4l_gpu_run_steps(&mmio, skip, 7u, &r), GTA4L_GPU_OK);
	CHECK_EQ(m.gcc[0x14u / 4u], 1u);
	CHECK_EQ(m.gcc[0x18u / 4u], 1u);

	m.delay_us = 0u;
	CHECK_EQ(gta4l_gpu_run_steps(&mmio, poll, 1u, &r), GTA4L_GPU_TIMEOUT);
	CHECK_EQ(r.failed_index, 0u);
	CHECK_EQ(m.delay_us, 50u);
	m.gcc[0x24u / 4u] = 1u;
	CHECK_EQ(gta4l_gpu_run_steps(&mmio, poll, 1u, &r), GTA4L_GPU_OK);
	CHECK_EQ(gta4l_gpu_run_steps(&mmio, bad, 1u, &r), GTA4L_GPU_INVALID);
	CHECK_EQ(gta4l_gpu_run_steps(&mmio, unaligned, 1u, &r),
	    GTA4L_GPU_INVALID);
	CHECK_EQ(gta4l_gpu_run_steps(&mmio, overskip, 1u, &r),
	    GTA4L_GPU_INVALID);
	CHECK_EQ(gta4l_gpu_run_steps(NULL, skip, 1u, &r), GTA4L_GPU_INVALID);
	CHECK_EQ(gta4l_gpu_run_steps(&mmio, NULL, 1u, NULL), GTA4L_GPU_INVALID);
}

static void
test_power(void)
{
	struct model m;
	struct gta4l_gpu_mmio mmio;
	struct gta4l_gpu_step_result r;
	struct gta4l_gpu_pll pll1;
	struct gta4l_gpu_rcg rcg;
	const struct gta4l_gpu_step *steps;
	size_t count = 0u;
	size_t i;

	steps = gta4l_gpu_power_program(&count);
	CHECK(steps != NULL && count > 40u);
	for (i = 0u; i < count; i++) {
		CHECK(steps[i].name != NULL);
		CHECK(steps[i].block == GTA4L_GPU_BLOCK_GCC ||
		    steps[i].block == GTA4L_GPU_BLOCK_GPUCC);
		if (steps[i].op == GTA4L_GPU_OP_POLL) {
			CHECK(steps[i].arg >= 200u && steps[i].arg <= 2000u);
		}
	}

	model_reset(&m);
	mmio = model_mmio_for(&m);
	CHECK_EQ(gta4l_gpu_run_steps(&mmio, steps, count, &r), GTA4L_GPU_OK);
	if (m.violation != NULL) {
		fprintf(stderr, "violation: %s\n", m.violation);
	}
	CHECK(m.violation == NULL);
	CHECK_EQ(m.kgsl_accesses, 0u);
	CHECK_EQ(r.skipped, 0u);
	/* gpucc-sm6115.c PLL1 640 MHz configuration at lock time. */
	CHECK_EQ(m.pll1_locked_l, GTA4L_GPU_PLL1_L);
	CHECK_EQ(m.pll1_locked_alpha, GTA4L_GPU_PLL1_ALPHA);
	CHECK_EQ(m.pll1_locked_config, GTA4L_GPU_PLL_CONFIG_CTL_VAL);
	CHECK_EQ(m.cc[(GTA4L_GPU_CC_PLL0 + GTA4L_GPU_PLL_L_VAL) / 4u],
	    GTA4L_GPU_PLL0_L);
	CHECK_EQ(m.cc[(GTA4L_GPU_CC_PLL0 + GTA4L_GPU_PLL_ALPHA_VAL_U) / 4u],
	    GTA4L_GPU_PLL0_ALPHA_U);
	CHECK_EQ(m.cc[(GTA4L_GPU_CC_PLL0 + GTA4L_GPU_PLL_USER_CTL) / 4u],
	    0x01000007u);
	CHECK_EQ(m.cc[(GTA4L_GPU_CC_PLL1 + GTA4L_GPU_PLL_USER_CTL) / 4u],
	    0x01200003u);
	/* PLL0 is configured but not started at the 320 MHz point. */
	CHECK_EQ(m.cc[(GTA4L_GPU_CC_PLL0 + GTA4L_GPU_PLL_MODE) / 4u], 0u);
	CHECK_EQ(m.gfx3d_cfg_at_update, GTA4L_GPU_G2_GFX3D_CFG);
	CHECK_EQ(m.gmu_cfg_at_update, GTA4L_GPU_G2_GMU_CFG);
	/* Resulting clock tree decodes to the G2 operating point. */
	gta4l_gpu_pll_decode(
	    m.cc[(GTA4L_GPU_CC_PLL1 + GTA4L_GPU_PLL_MODE) / 4u],
	    m.cc[(GTA4L_GPU_CC_PLL1 + GTA4L_GPU_PLL_L_VAL) / 4u],
	    m.cc[(GTA4L_GPU_CC_PLL1 + GTA4L_GPU_PLL_ALPHA_VAL) / 4u],
	    m.cc[(GTA4L_GPU_CC_PLL1 + GTA4L_GPU_PLL_ALPHA_VAL_U) / 4u],
	    m.cc[(GTA4L_GPU_CC_PLL1 + GTA4L_GPU_PLL_USER_CTL) / 4u], &pll1);
	CHECK_EQ(pll1.running, 1u);
	CHECK_EQ(pll1.rate_hz, 639999999ull);
	gta4l_gpu_gfx3d_rcg_decode(m.cc[GTA4L_GPU_CC_GX_GFX3D_CMD_RCGR / 4u],
	    m.cc[(GTA4L_GPU_CC_GX_GFX3D_CMD_RCGR + GTA4L_GPU_RCG_CFG) / 4u],
	    0u, pll1.rate_hz, &rcg);
	CHECK(rcg.rate_hz >= 319999999ull && rcg.rate_hz <= 320000000ull);
	gta4l_gpu_gmu_rcg_decode(m.cc[GTA4L_GPU_CC_GMU_CMD_RCGR / 4u],
	    m.cc[(GTA4L_GPU_CC_GMU_CMD_RCGR + GTA4L_GPU_RCG_CFG) / 4u],
	    0u, 0u, &rcg);
	CHECK_EQ(rcg.rate_hz, 200000000ull);
	/* GDSC wait values from gdsc_init() and both domains powered. */
	CHECK_EQ(m.cc[GTA4L_GPU_CC_CX_GDSCR / 4u] & 0x00fff007u, 0x00282000u);
	CHECK_EQ(m.cc[GTA4L_GPU_CC_GX_GDSCR / 4u] & 0x00fff007u, 0x00282000u);
	CHECK(m.cc[GTA4L_GPU_CC_CX_GDS_HW_CTRL / 4u] & GTA4L_GPU_GDSC_PWR_ON);
	CHECK(m.cc[GTA4L_GPU_CC_GX_GDSCR / 4u] & GTA4L_GPU_GDSC_PWR_ON);
	CHECK_EQ(m.cc[GTA4L_GPU_CC_GX_CLAMP_IO_CTRL / 4u], 0u);
	CHECK_EQ(m.cc[GTA4L_GPU_CC_CX_GMU_CBCR / 4u] & 0xff0u, 0xff0u);
	CHECK_EQ(m.cc[GTA4L_GPU_CC_GX_GFX3D_CBCR / 4u] & 0x6000u, 0x6000u);
	CHECK_EQ(m.gcc[GTA4L_GPU_GCC_APCS_CLOCK_BRANCH_ENA / 4u] &
	    0x18000u, 0x18000u);
	{
		struct gta4l_gpu_power power;

		memset(&power, 0, sizeof(power));
		power.gpucc_valid = 1u;
		power.gcc_cfg_ahb = m.gcc[GTA4L_GPU_GCC_GPU_CFG_AHB_CBCR / 4u];
		power.gcc_memnoc_gfx =
		    m.gcc[GTA4L_GPU_GCC_GPU_MEMNOC_GFX_CBCR / 4u];
		power.gcc_snoc_dvm_gfx =
		    m.gcc[GTA4L_GPU_GCC_GPU_SNOC_DVM_GFX_CBCR / 4u];
		power.gcc_bimc_gpu_axi =
		    m.gcc[GTA4L_GPU_GCC_BIMC_GPU_AXI_CBCR / 4u];
		power.cx_gds_hw_ctrl = m.cc[GTA4L_GPU_CC_CX_GDS_HW_CTRL / 4u];
		power.gx_gdscr = m.cc[GTA4L_GPU_CC_GX_GDSCR / 4u];
		power.cc_ahb = m.cc[GTA4L_GPU_CC_AHB_CBCR / 4u];
		power.cc_smmu_vote =
		    m.cc[GTA4L_GPU_CC_HLOS1_VOTE_SMMU_CBCR / 4u];
		power.cc_gx_gfx3d = m.cc[GTA4L_GPU_CC_GX_GFX3D_CBCR / 4u];
		power.cc_cx_gmu = m.cc[GTA4L_GPU_CC_CX_GMU_CBCR / 4u];
		power.cc_cxo = m.cc[GTA4L_GPU_CC_CXO_CBCR / 4u];
		/* The G1 gates now allow both the SMMU and the core. */
		CHECK_EQ(gta4l_gpu_smmu_gate(&power), 0u);
		CHECK_EQ(gta4l_gpu_core_gate(&power), 0u);
	}

	/* Running PLLs are not reconfigured and PLL1 is not restarted. */
	model_reset(&m);
	m.cc[(GTA4L_GPU_CC_PLL0 + GTA4L_GPU_PLL_MODE) / 4u] = 0x80000007u;
	m.cc[(GTA4L_GPU_CC_PLL1 + GTA4L_GPU_PLL_MODE) / 4u] = 0x80000007u;
	m.cc[(GTA4L_GPU_CC_PLL1 + GTA4L_GPU_PLL_L_VAL) / 4u] = 0x21u;
	mmio = model_mmio_for(&m);
	CHECK_EQ(gta4l_gpu_run_steps(&mmio, steps, count, &r), GTA4L_GPU_OK);
	CHECK(m.violation == NULL);
	CHECK_EQ(r.skipped, 15u);
	CHECK_EQ(m.cc[(GTA4L_GPU_CC_PLL0 + GTA4L_GPU_PLL_L_VAL) / 4u], 0u);

	/* A GX GDSC that never powers stops the program at its poll. */
	model_reset(&m);
	m.gx_never_on = 1u;
	mmio = model_mmio_for(&m);
	CHECK_EQ(gta4l_gpu_run_steps(&mmio, steps, count, &r),
	    GTA4L_GPU_TIMEOUT);
	CHECK(strcmp(steps[r.failed_index].name, "gx-gdsc-on") == 0);
	CHECK_EQ(m.cc[GTA4L_GPU_CC_GX_GFX3D_CBCR / 4u] & 1u, 0u);
	CHECK_EQ(m.kgsl_accesses, 0u);
}

/* ---- hw_init table ---------------------------------------------------- */
struct reg_file {
	uint32_t kgsl[GTA4L_GPU_KGSL_SIZE / 4u];
	uint32_t gmuw[GTA4L_GPU_GMU_WRAPPER_SIZE / 4u];
	uint32_t writes;
	uint32_t bad;
};

static uint32_t
rf_read(void *context, uint32_t block, uint32_t offset)
{
	struct reg_file *rf = context;

	if (block == GTA4L_GPU_BLOCK_KGSL && offset < GTA4L_GPU_KGSL_SIZE) {
		return rf->kgsl[offset / 4u];
	}
	if (block == GTA4L_GPU_BLOCK_GMUW &&
	    offset < GTA4L_GPU_GMU_WRAPPER_SIZE) {
		return rf->gmuw[offset / 4u];
	}
	rf->bad++;
	return 0u;
}

static void
rf_write(void *context, uint32_t block, uint32_t offset, uint32_t value)
{
	struct reg_file *rf = context;

	rf->writes++;
	if (block == GTA4L_GPU_BLOCK_KGSL && offset < GTA4L_GPU_KGSL_SIZE) {
		rf->kgsl[offset / 4u] = value;
	} else if (block == GTA4L_GPU_BLOCK_GMUW &&
	    offset < GTA4L_GPU_GMU_WRAPPER_SIZE) {
		rf->gmuw[offset / 4u] = value;
	} else {
		rf->bad++;
	}
}

static void
rf_delay(void *context, uint32_t us)
{
	(void)context;
	(void)us;
}

/* Independent spellings of the Linux macros. */
static uint32_t
prot(uint32_t reg, uint32_t len, int nordwr)
{
	return (nordwr ? 0x80000000u : 0u) | ((len & 0x3fffu) << 18) |
	    (reg & 0x3ffffu);
}

static void
test_hwinit(void)
{
	static struct reg_file rf;
	struct gta4l_gpu_mmio mmio = { &rf, rf_read, rf_write, rf_delay };
	struct gta4l_gpu_step_result r;
	const struct gta4l_gpu_step *steps;
	size_t count = 0u;
	size_t i;
	size_t hwcg = 0u;
	size_t skip_at = 0u;
	static const struct {
		uint32_t reg;
		uint32_t len;
		int nordwr;
	} a630[32] = {
		{ 0x00000, 0x04ff, 0 }, { 0x00501, 0x0005, 0 },
		{ 0x0050b, 0x02f4, 0 }, { 0x0050e, 0x0000, 1 },
		{ 0x00510, 0x0000, 1 }, { 0x00534, 0x0000, 1 },
		{ 0x00800, 0x0082, 1 }, { 0x008a0, 0x0008, 1 },
		{ 0x008ab, 0x0024, 1 }, { 0x008de, 0x00ae, 0 },
		{ 0x00900, 0x004d, 1 }, { 0x0098d, 0x0272, 1 },
		{ 0x00e00, 0x0001, 1 }, { 0x00e03, 0x000c, 1 },
		{ 0x03c00, 0x00c3, 1 }, { 0x03cc4, 0x1fff, 0 },
		{ 0x08630, 0x01cf, 1 }, { 0x08e00, 0x0000, 1 },
		{ 0x08e08, 0x0000, 1 }, { 0x08e50, 0x001f, 1 },
		{ 0x09624, 0x01db, 1 }, { 0x09e70, 0x0001, 1 },
		{ 0x09e78, 0x0187, 1 }, { 0x0a630, 0x01cf, 1 },
		{ 0x0ae02, 0x0000, 1 }, { 0x0ae50, 0x032f, 1 },
		{ 0x0b604, 0x0000, 1 }, { 0x0be02, 0x0001, 1 },
		{ 0x0be20, 0x17df, 1 }, { 0x0f000, 0x0bff, 1 },
		{ 0x0fc00, 0x1fff, 0 }, { 0x11c00, 0x0000, 1 },
	};
#define K(d) rf.kgsl[(d)]
#define GW_(d) rf.gmuw[GTA4L_GPU_GMUW_OFFSET(d) / 4u]

	steps = gta4l_gpu_hwinit_program(&count);
	CHECK(steps != NULL);
	for (i = 0u; i < count; i++) {
		if (steps[i].block == GTA4L_GPU_BLOCK_KGSL) {
			CHECK(steps[i].offset < GTA4L_GPU_KGSL_SIZE);
		} else {
			CHECK_EQ(steps[i].block, GTA4L_GPU_BLOCK_GMUW);
			CHECK(steps[i].offset < GTA4L_GPU_GMU_WRAPPER_SIZE);
		}
		if (steps[i].name != NULL && strcmp(steps[i].name, "hwcg") == 0) {
			hwcg++;
		}
		if (steps[i].op == GTA4L_GPU_OP_SKIP_IF) {
			skip_at = i;
		}
	}
	/* a612_hwcg has 46 entries; the skip covers them and CLOCK_CNTL. */
	CHECK_EQ(hwcg, 46u);
	CHECK_EQ(steps[skip_at].arg, 47u);
	CHECK(strcmp(steps[skip_at + 47u].name, "rbbm-clock-cntl") == 0);
	CHECK_EQ(GTA4L_GPU_GMUW_OFFSET(GTA4L_A6XX_GMU_AO_GMU_CGC_MODE_CNTL),
	    0x24c24u);
	CHECK_EQ(GTA4L_GPU_GMUW_OFFSET(
	    GTA4L_A6XX_GMU_CX_GMU_POWER_COUNTER_ENABLE), 0x14100u);

	memset(&rf, 0, sizeof(rf));
	GW_(GTA4L_A6XX_GMU_CX_GMU_POWER_COUNTER_SELECT_0) = 0xabcdef12u;
	K(GTA4L_A6XX_GBIF_HALT) = 1u;
	CHECK_EQ(gta4l_gpu_run_steps(&mmio, steps, count, &r), GTA4L_GPU_OK);
	CHECK_EQ(rf.bad, 0u);
	CHECK_EQ(K(GTA4L_A6XX_GBIF_HALT), 0u);
	for (i = 0u; i < 12u; i++) {
		static const uint32_t modes[12] = {
			0x842, 0xc01, 0x8601, 0x8e05, 0x9e01, 0xbe05, 0xa601,
			0x9601, 0xe00, 0xae01, 0xb601, 0xf810
		};
		CHECK_EQ(K(modes[i]), 1u);
	}
	CHECK_EQ(K(0x00b0), 0x22222222u);
	CHECK_EQ(K(0x0116), 0x04104004u);
	CHECK_EQ(K(0x011a), 0x00000555u);
	CHECK_EQ(K(GTA4L_A6XX_RBBM_CLOCK_CNTL), 0xaaa8aa82u);
	CHECK_EQ(GW_(GTA4L_A6XX_GMU_AO_GMU_CGC_MODE_CNTL), 0x00020202u);
	CHECK_EQ(GW_(GTA4L_A6XX_GMU_AO_GMU_CGC_DELAY_CNTL), 0x00010111u);
	CHECK_EQ(GW_(GTA4L_A6XX_GMU_AO_GMU_CGC_HYST_CNTL), 0x00005555u);
	for (i = 0u; i < 4u; i++) {
		CHECK_EQ(K(0x3c03 + i), 0x00071620u);
	}
	CHECK_EQ(K(0x11), 0x3u);
	CHECK_EQ(K(0x50b), 0xffffffffu);
	CHECK_EQ(((uint64_t)K(0xe06) << 32) | K(0xe05), 0x1fffffffff000ull + 0xfc0u);
	CHECK_EQ(((uint64_t)K(0xe0a) << 32) | K(0xe09), 0x1fffffffff000ull);
	CHECK_EQ(((uint64_t)K(0xe08) << 32) | K(0xe07), 0x1fffffffff000ull);
	CHECK_EQ(K(0xe0b), 0x00100000u);
	CHECK_EQ(K(0xe0d), 0x00120fffu);
	CHECK_EQ(K(0xe18), 0x804u);
	CHECK_EQ(K(0xe17), 0x4u);
	CHECK_EQ(K(0x8c2), 0x00800060u);
	CHECK_EQ(K(0x8c1), 0x40201b16u);
	CHECK_EQ(K(0x8c3), 48u);
	CHECK_EQ(K(0x90e), 47u);
	CHECK_EQ(K(0x9e00), 0x00080000u);
	CHECK_EQ(K(0x98d), 1u);
	CHECK_EQ(K(0x500), 1u);
	/* a6xx_set_ubwc_config(): UBWC 1.0, hbb 14. */
	{
		uint32_t hbb = 14u - 13u;
		uint32_t nc = (0u << 12) | ((hbb >> 2) << 10) | (1u << 3) |
		    ((hbb & 3u) << 1) | 1u;

		CHECK_EQ(K(0x8e08), nc);
		CHECK_EQ(K(0xb604), nc);
		CHECK_EQ(K(0xae02), nc);
		CHECK_EQ(K(0xe01), (1u << 23) | ((hbb & 3u) << 21));
	}
	CHECK_EQ(K(0x534), 0u);
	CHECK_EQ(K(0x1f), 0x4003ffffu);
	CHECK_EQ(K(0xe19), 0x81u);
	CHECK_EQ(GW_(GTA4L_A6XX_GMU_AO_GPU_CX_BUSY_MASK), 0xff000000u);
	CHECK_EQ(GW_(GTA4L_A6XX_GMU_CX_GMU_POWER_COUNTER_SELECT_0),
	    0xabcdef20u);
	CHECK_EQ(GW_(GTA4L_A6XX_GMU_CX_GMU_POWER_COUNTER_ENABLE), 1u);
	CHECK_EQ(K(0x84f), 0xbu);
	for (i = 0u; i < 32u; i++) {
		CHECK_EQ(K(0x850 + i), prot(a630[i].reg, a630[i].len,
		    a630[i].nordwr));
	}
	CHECK_EQ(K(0x38), 0x2u | 0x40u | 0x200u | 0x2000u | 0x4000u | 0x8000u |
	    0x100000u | 0x400000u | 0x800000u | 0x1000000u | 0x2000000u);
	/* HWCG is not reprogrammed when already correct. */
	memset(&rf, 0, sizeof(rf));
	K(GTA4L_A6XX_RBBM_CLOCK_CNTL) = 0xaaa8aa82u;
	CHECK_EQ(gta4l_gpu_run_steps(&mmio, steps, count, &r), GTA4L_GPU_OK);
	CHECK_EQ(r.skipped, 47u);
	CHECK_EQ(K(0x00b0), 0u);
#undef K
#undef GW_
}

/* ---- PM4 ------------------------------------------------------------------ */
static uint32_t
brute_odd_parity(uint32_t v)
{
	uint32_t ones = 0u;

	while (v != 0u) {
		ones += v & 1u;
		v >>= 1;
	}
	return (ones & 1u) ? 0u : 1u;
}

static void
test_pm4(void)
{
	uint32_t words[64];
	struct gta4l_gpu_ring ring;
	uint32_t v;

	for (v = 0u; v < 0x40000u; v += 7u) {
		CHECK_EQ(gta4l_pm4_odd_parity(v), brute_odd_parity(v));
	}
	CHECK_EQ(gta4l_pm4_odd_parity(0xffffffffu), brute_odd_parity(0xffffffffu));
	/* OUT_PKT7(CP_ME_INIT, 8) and OUT_PKT7(CP_NOP, 0). */
	CHECK_EQ(gta4l_pm4_type7(GTA4L_CP_ME_INIT, 8u), 0x70c80008u);
	CHECK_EQ(gta4l_pm4_type7(GTA4L_CP_NOP, 0u), 0x70108000u);
	CHECK_EQ(gta4l_pm4_type7(GTA4L_CP_EVENT_WRITE, 4u),
	    0x70000000u | 4u | (0u << 15) | (70u << 16) | (0u << 23));
	CHECK_EQ(gta4l_pm4_type4(GTA4L_A6XX_CP_SCRATCH(7), 1u),
	    0x40000000u | 1u | (0u << 7) | (0x88au << 8) |
	    (brute_odd_parity(0x88au) << 27));

	gta4l_gpu_ring_init(&ring, words, 64u);
	CHECK_EQ(gta4l_gpu_emit_me_init(&ring), GTA4L_GPU_OK);
	CHECK_EQ(ring.wptr, 9u);
	CHECK_EQ(words[1], 0x2fu);
	CHECK_EQ(words[2], 3u);
	CHECK_EQ(words[3], 0x20000000u);
	CHECK_EQ(gta4l_gpu_emit_secure_mode(&ring, 0u), GTA4L_GPU_OK);
	CHECK_EQ(words[9], gta4l_pm4_type7(102u, 1u));
	CHECK_EQ(words[10], 0u);
	CHECK_EQ(gta4l_gpu_emit_where_am_i(&ring, 0x1a0010000ull),
	    GTA4L_GPU_OK);
	CHECK_EQ(words[12], 0xa0010000u);
	CHECK_EQ(words[13], 1u);
	CHECK_EQ(gta4l_gpu_emit_mem_write(&ring, 0xa0011000ull, 0xc0ffee01u),
	    GTA4L_GPU_OK);
	CHECK_EQ(words[14], gta4l_pm4_type7(61u, 3u));
	CHECK_EQ(words[17], 0xc0ffee01u);
	CHECK_EQ(gta4l_gpu_emit_reg_to_mem(&ring, 0x88au, 0xa0010080ull),
	    GTA4L_GPU_OK);
	CHECK_EQ(words[19], 0x88au | (1u << 18));
	CHECK_EQ(gta4l_gpu_emit_fence(&ring, 0xa0010040ull, 7u), GTA4L_GPU_OK);
	CHECK_EQ(words[22], gta4l_pm4_type7(70u, 4u));
	CHECK_EQ(words[23], 4u);
	CHECK_EQ(words[26], 7u);
	CHECK_EQ(ring.wptr, 27u);
	/* Overflow latches and leaves the ring untouched. */
	gta4l_gpu_ring_init(&ring, words, 10u);
	CHECK_EQ(gta4l_gpu_emit_me_init(&ring), GTA4L_GPU_OK);
	CHECK_EQ(gta4l_gpu_emit_secure_mode(&ring, 0u), GTA4L_GPU_INVALID);
	CHECK_EQ(ring.overflow, 1u);
	CHECK_EQ(ring.wptr, 9u);
	CHECK_EQ(gta4l_gpu_emit_where_am_i(&ring, 0u), GTA4L_GPU_INVALID);
	gta4l_gpu_ring_init(&ring, NULL, 10u);
	CHECK_EQ(gta4l_gpu_emit_me_init(&ring), GTA4L_GPU_INVALID);
	gta4l_gpu_ring_init(NULL, words, 1u);
	CHECK_EQ(gta4l_gpu_ring_emit(NULL, words, 1u), GTA4L_GPU_INVALID);
	CHECK_EQ(GTA4L_GPU_RB_CNTL, (12u) | (2u << 8) | (1u << 27));
}

/* ---- SMMU / SCM / firmware ---------------------------------------------- */
static void
test_smmu_scm_fw(void)
{
	struct gta4l_gpu_smmu_id id;
	struct gta4l_gpu_smmu_choice c;
	struct gta4l_wifi_scm_call call;
	uint32_t smr[16];
	uint32_t s2cr[16];
	uint8_t sqe[64];
	uint32_t version;
	uint32_t whereami;
	char path[32];

	CHECK_EQ(gta4l_gpu_smmu_decode((1u << 30) | (1u << 29) | 16u,
	    (2u << 28) | 8u, (1u << 12) | 0x11u, GTA4L_GPU_SMMU_SIZE, &id),
	    GTA4L_GPU_OK);
	memset(smr, 0, sizeof(smr));
	memset(s2cr, 0, sizeof(s2cr));
	/* Empty SMMU: first SMR, CB0. */
	CHECK_EQ(gta4l_gpu_smmu_choose(&id, smr, s2cr, &c), GTA4L_GPU_OK);
	CHECK_EQ(c.smr_index, 0);
	CHECK_EQ(c.cb, 0);
	CHECK_EQ(c.reused_smr, 0u);
	/* An existing GPU SMR is reused; a foreign CB0 user blocks CB0. */
	smr[0] = GTA4L_GPU_SMMU_SMR_VALID | 0x1a0u;
	s2cr[0] = 0x3u;
	smr[4] = GTA4L_GPU_SMMU_SMR_VALID | (1u << 16);
	s2cr[4] = 0x00010000u;
	CHECK_EQ(gta4l_gpu_smmu_choose(&id, smr, s2cr, &c), GTA4L_GPU_OK);
	CHECK_EQ(c.smr_index, 4);
	CHECK_EQ(c.reused_smr, 1u);
	CHECK_EQ(c.cb, 0);
	s2cr[0] = 0x0u;
	CHECK_EQ(gta4l_gpu_smmu_choose(&id, smr, s2cr, &c), GTA4L_GPU_INVALID);
	CHECK_EQ(c.cb_busy, 1u);
	CHECK_EQ(c.cb, -1);
	/* No GPU SMR and none free. */
	{
		uint32_t full[16];
		uint32_t i;

		for (i = 0u; i < 16u; i++) {
			full[i] = GTA4L_GPU_SMMU_SMR_VALID | (0x100u + i);
			s2cr[i] = 0x00020000u;
		}
		CHECK_EQ(gta4l_gpu_smmu_choose(&id, full, s2cr, &c),
		    GTA4L_GPU_INVALID);
		CHECK_EQ(c.smr_index, -1);
	}
	CHECK_EQ(gta4l_gpu_smmu_choose(NULL, smr, s2cr, &c), GTA4L_GPU_INVALID);
	CHECK_EQ(gta4l_gpu_smmu_choose(&id, smr, s2cr, NULL), GTA4L_GPU_INVALID);
	CHECK_EQ(GTA4L_GPU_SMMU_SMR_GPU, 0x80010000u);
	CHECK(GTA4L_GPU_IOVA_BASE + GTA4L_GPU_POOL_BYTES <= 0x100000000ull);
	CHECK(GTA4L_GPU_IOVA_BASE >= GTA4L_GPU_GMEM_VA + GTA4L_GPU_GMEM_BYTES);

	gta4l_gpu_scm_smmu_aperture(0u, &call);
	CHECK_EQ(call.function, 0x42000c1bull);
	CHECK_EQ(call.arginfo, 4ull);
	CHECK_EQ(call.args[0], 0xffff0000ull);
	CHECK_EQ(call.args[3], 0xffffffffull);
	gta4l_gpu_scm_smmu_aperture(0u, NULL);

	memset(sqe, 0, sizeof(sqe));
	sqe[4] = 0x97; sqe[5] = 0xe1; sqe[6] = 0x6e; sqe[7] = 0x01;
	CHECK_EQ(gta4l_gpu_sqe_check(sqe, sizeof(sqe), &version, &whereami),
	    GTA4L_GPU_OK);
	CHECK_EQ(version, 0x197u);
	CHECK_EQ(whereami, 1u);
	sqe[4] = 0x50; sqe[5] = 0x01;
	CHECK_EQ(gta4l_gpu_sqe_check(sqe, sizeof(sqe), &version, &whereami),
	    GTA4L_GPU_INVALID);
	CHECK_EQ(version, 0x150u);
	CHECK_EQ(whereami, 0u);
	sqe[4] = 0x5a; sqe[12] = 0x01;
	CHECK_EQ(gta4l_gpu_sqe_check(sqe, sizeof(sqe), &version, &whereami),
	    GTA4L_GPU_OK);
	CHECK_EQ(gta4l_gpu_sqe_check(sqe, 6u, NULL, NULL), GTA4L_GPU_INVALID);
	CHECK_EQ(gta4l_gpu_sqe_check(NULL, 64u, NULL, NULL), GTA4L_GPU_INVALID);
	CHECK_EQ(gta4l_gpu_sqe_check(sqe, 0x10000u, NULL, NULL),
	    GTA4L_GPU_INVALID);

	CHECK_EQ(gta4l_gpu_firmware_pin_count, 3u);
	CHECK(gta4l_gpu_firmware_pin_find("a630_sqe.fw") != NULL);
	CHECK_EQ(gta4l_gpu_firmware_pin_find("a630_sqe.fw")->bytes, 32264u);
	CHECK_EQ(gta4l_gpu_firmware_pin_find("a610_zap.mdt")->bytes, 6860u);
	CHECK_EQ(gta4l_gpu_firmware_pin_find("a610_zap.b02")->bytes, 2096u);
	CHECK(gta4l_gpu_firmware_pin_find("a610_zap.b01") == NULL);
	CHECK(gta4l_gpu_firmware_pin_find(NULL) == NULL);
	CHECK_EQ(gta4l_gpu_zap_segment_path(2u, path, sizeof(path)),
	    GTA4L_GPU_OK);
	CHECK(strcmp(path, "image/a610_zap.b02") == 0);
	CHECK(strcmp(path + 6, "a610_zap.b02") == 0);
	CHECK_EQ(gta4l_gpu_zap_segment_path(100u, path, sizeof(path)),
	    GTA4L_GPU_INVALID);
	CHECK_EQ(gta4l_gpu_zap_segment_path(1u, path, 8u), GTA4L_GPU_INVALID);
	CHECK_EQ(gta4l_gpu_mode_supported(2u), 1);
	CHECK_EQ(gta4l_gpu_mode_supported(3u), 1);
	CHECK_EQ(gta4l_gpu_mode_supported(4u), 1);
	/* Pool layout: ring, SQE, memptrs and test page do not overlap. */
	CHECK(GTA4L_GPU_POOL_RING + GTA4L_GPU_RING_BYTES <= GTA4L_GPU_POOL_SQE);
	CHECK(GTA4L_GPU_POOL_SQE + GTA4L_GPU_SQE_MAX_BYTES <=
	    GTA4L_GPU_POOL_MEMPTRS);
	CHECK(GTA4L_GPU_POOL_MEMPTRS + 0x1000u <= GTA4L_GPU_POOL_TEST);
	CHECK(GTA4L_GPU_POOL_TEST + 0x1000u <= GTA4L_GPU_POOL_BYTES);
}

/* Optional: verify the pins against stock files kept outside the tree. */
static int
verify_dir(const char *dir)
{
	size_t i;

	for (i = 0u; i < gta4l_gpu_firmware_pin_count; i++) {
		const struct gta4l_wifi_firmware_pin *pin =
		    &gta4l_gpu_firmware_pins[i];
		char path[1024];
		static uint8_t data[65536];
		FILE *f;
		size_t n;

		snprintf(path, sizeof(path), "%s/%s", dir, pin->name);
		f = fopen(path, "rb");
		if (f == NULL) {
			fprintf(stderr, "missing %s\n", path);
			return 1;
		}
		n = fread(data, 1u, sizeof(data), f);
		fclose(f);
		if (gta4l_wifi_firmware_verify(data, n, pin) != GTA4L_WIFI_OK) {
			fprintf(stderr, "MISMATCH %s\n", pin->name);
			return 1;
		}
		if (strcmp(pin->name, "a630_sqe.fw") == 0) {
			uint32_t version = 0u;
			uint32_t whereami = 0u;

			if (gta4l_gpu_sqe_check(data, n, &version, &whereami) !=
			    GTA4L_GPU_OK || version != 0x197u || !whereami) {
				fprintf(stderr, "sqe version 0x%x\n", version);
				return 1;
			}
		}
		printf("PINNED %s %zu\n", pin->name, n);
	}
	return 0;
}

static void
test_allow_exec(void)
{
	static struct gta4l_wifi_smmu_tables t;
	uint64_t l3[GTA4L_WIFI_SMMU_L3_PAGES] = { 0x3000u, 0x4000u, 0x5000u,
	    0x6000u };
	uint32_t i;

	CHECK_EQ(gta4l_wifi_smmu_init(&t, 0x1000u, 0x2000u, l3), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_smmu_map(&t, GTA4L_GPU_IOVA_BASE, 0x80000000ull,
	    GTA4L_GPU_POOL_BYTES, 0u), GTA4L_WIFI_OK);
	CHECK((t.l3[0][8] & GTA4L_WIFI_SMMU_PTE_UXN) != 0u);
	CHECK_EQ(gta4l_gpu_smmu_allow_exec(&t, GTA4L_GPU_IOVA_BASE,
	    GTA4L_GPU_POOL_BYTES), (int)(GTA4L_GPU_POOL_BYTES / 4096u));
	for (i = 0u; i < GTA4L_GPU_POOL_BYTES / 4096u; i++) {
		uint64_t pte = t.l3[0][i];

		CHECK((pte & (GTA4L_WIFI_SMMU_PTE_PXN |
		    GTA4L_WIFI_SMMU_PTE_UXN)) == 0u);
		/* Address, AF and access bits are unchanged. */
		CHECK_EQ(pte & GTA4L_WIFI_SMMU_PTE_ADDR_MASK,
		    0x80000000ull + i * 4096u);
		CHECK((pte & GTA4L_WIFI_SMMU_PTE_AF) != 0u);
	}
	CHECK_EQ(gta4l_gpu_smmu_allow_exec(&t, GTA4L_GPU_IOVA_BASE,
	    GTA4L_GPU_POOL_BYTES), 0);
	/* Unmapped or out-of-window ranges are refused. */
	CHECK_EQ(gta4l_gpu_smmu_allow_exec(&t, GTA4L_GPU_IOVA_BASE +
	    GTA4L_GPU_POOL_BYTES, 4096u), -1);
	CHECK_EQ(gta4l_gpu_smmu_allow_exec(&t, 0x1000u, 4096u), -1);
	CHECK_EQ(gta4l_gpu_smmu_allow_exec(&t, GTA4L_GPU_IOVA_BASE, 100u), -1);
	CHECK_EQ(gta4l_gpu_smmu_allow_exec(NULL, GTA4L_GPU_IOVA_BASE, 4096u),
	    -1);
	/* SQE pages become read-only; the rest of the pool stays writable. */
	CHECK_EQ(gta4l_gpu_smmu_set_readonly(&t, GTA4L_GPU_IOVA_BASE +
	    GTA4L_GPU_POOL_SQE, GTA4L_GPU_SQE_MAX_BYTES),
	    (int)(GTA4L_GPU_SQE_MAX_BYTES / 4096u));
	for (i = 0u; i < GTA4L_GPU_POOL_BYTES / 4096u; i++) {
		int sqe = i >= GTA4L_GPU_POOL_SQE / 4096u &&
		    i < (GTA4L_GPU_POOL_SQE + GTA4L_GPU_SQE_MAX_BYTES) / 4096u;

		CHECK_EQ((t.l3[0][i] & GTA4L_GPU_SMMU_PTE_AP_RDONLY) != 0u,
		    sqe);
	}
	CHECK_EQ(gta4l_gpu_smmu_set_readonly(&t, GTA4L_GPU_IOVA_BASE +
	    GTA4L_GPU_POOL_SQE, 4096u), 0);
	/* FAT mount size: the larger of the GPT size and the FAT claim. */
	{
		uint8_t boot[512];

		memset(boot, 0, sizeof(boot));
		CHECK_EQ(gta4l_gpu_fat_mount_bytes(boot, 0x4000000ull),
		    0x4000000ull);
		boot[11] = 0x00; boot[12] = 0x02;
		boot[32] = 0x00; boot[33] = 0x08; boot[34] = 0x02;
		CHECK_EQ(gta4l_gpu_fat_mount_bytes(boot, 0x4000000ull),
		    0x20800ull * 512u);
		CHECK_EQ(gta4l_gpu_fat_mount_bytes(boot, 0x8000000ull),
		    0x8000000ull);
		boot[19] = 0x10; boot[20] = 0x00;
		CHECK_EQ(gta4l_gpu_fat_mount_bytes(boot, 0x1000ull),
		    0x10ull * 512u);
		boot[12] = 0x10;
		CHECK_EQ(gta4l_gpu_fat_mount_bytes(boot, 0x1000ull), 0x1000ull);
		CHECK_EQ(gta4l_gpu_fat_mount_bytes(NULL, 7u), 7u);
	}
}

static void
test_2d(void)
{
	static uint32_t words[1024];
	struct gta4l_gpu_ring ring;
	uint32_t i;
	int blit_at = -1;
	int ccu_at = -1;
	int marker_at = -1;
	int flush_after = -1;

	CHECK_EQ(GTA4L_A610_RB_CCU_CNTL_SYSMEM, 0x01000001u);
	CHECK_EQ(GTA4L_A610_A2D_BLT_CNTL_FILL, 0x00f03080u);
	CHECK_EQ(GTA4L_A610_A2D_OUTPUT_INFO, 0x0000f180u);
	CHECK_EQ(GTA4L_A610_A2D_DEST_INFO_BGRA8, 0x00000430u);
	gta4l_gpu_ring_init(&ring, words, 1024u);
	CHECK_EQ(gta4l_gpu_emit_2d_init(&ring), GTA4L_GPU_OK);
	CHECK_EQ(words[0], gta4l_pm4_type7(GTA4L_CP_WAIT_FOR_IDLE, 0u));
	CHECK_EQ(words[1], gta4l_pm4_type4(0x9804u, 1u));
	CHECK_EQ(words[2], 0xfu);
	i = ring.wptr;
	CHECK_EQ(gta4l_gpu_emit_2d_fill(&ring, 0xa0020000ull, 512u, 32u, 16u,
	    64u, 64u, 0xffu, 0u, 0u, 0xffu, 0xa00100c0ull), GTA4L_GPU_OK);
	for (; i < ring.wptr; i++) {
		if (words[i] == gta4l_pm4_type7(GTA4L_CP_BLIT, 1u)) {
			blit_at = (int)i;
			CHECK_EQ(words[i + 1u], GTA4L_BLIT_OP_SCALE);
		}
		if (words[i] == gta4l_pm4_type4(GTA4L_A6XX_RB_CCU_CNTL, 1u)) {
			ccu_at = (int)i;
			CHECK_EQ(words[i + 1u], GTA4L_A610_RB_CCU_CNTL_SYSMEM);
		}
		if (words[i] == gta4l_pm4_type7(GTA4L_CP_SET_MARKER, 1u)) {
			marker_at = (int)i;
			CHECK_EQ(words[i + 1u], GTA4L_RM6_BLIT2DSCALE);
		}
		if (words[i] == gta4l_pm4_type4(GTA4L_A6XX_GRAS_A2D_DEST_TL, 2u)) {
			CHECK_EQ(words[i + 1u], 32u | (16u << 16));
			CHECK_EQ(words[i + 2u], 95u | (79u << 16));
		}
		if (words[i] == gta4l_pm4_type4(GTA4L_A6XX_RB_A2D_DEST_BUFFER_INFO,
		    4u)) {
			CHECK_EQ(words[i + 1u], 0x430u);
			CHECK_EQ(words[i + 2u], 0xa0020000u);
			CHECK_EQ(words[i + 4u], 512u >> 6);
		}
		if (words[i] == gta4l_pm4_type4(GTA4L_A6XX_RB_A2D_CLEAR_COLOR_DW0,
		    4u)) {
			CHECK_EQ(words[i + 1u], 0xffu);
			CHECK_EQ(words[i + 2u], 0u);
			CHECK_EQ(words[i + 4u], 0xffu);
		}
		if (blit_at >= 0 && flush_after < 0 &&
		    words[i] == gta4l_pm4_type7(GTA4L_CP_EVENT_WRITE, 4u) &&
		    words[i + 1u] == GTA4L_PC_CCU_FLUSH_COLOR_TS) {
			flush_after = (int)i;
			CHECK_EQ(words[i + 2u], 0xa00100c0u);
		}
	}
	CHECK(marker_at >= 0 && ccu_at > marker_at && blit_at > ccu_at &&
	    flush_after > blit_at);
	/* Argument checks: alignment, pitch, extent. */
	CHECK_EQ(gta4l_gpu_emit_2d_fill(&ring, 0xa0020010ull, 512u, 0u, 0u, 1u,
	    1u, 0u, 0u, 0u, 0u, 0u), GTA4L_GPU_INVALID);
	CHECK_EQ(gta4l_gpu_emit_2d_fill(&ring, 0xa0020000ull, 500u, 0u, 0u, 1u,
	    1u, 0u, 0u, 0u, 0u, 0u), GTA4L_GPU_INVALID);
	CHECK_EQ(gta4l_gpu_emit_2d_fill(&ring, 0xa0020000ull, 512u, 100u, 0u,
	    100u, 1u, 0u, 0u, 0u, 0u, 0u), GTA4L_GPU_INVALID);
	CHECK_EQ(gta4l_gpu_emit_2d_fill(&ring, 0xa0020000ull, 512u, 0u, 0u, 0u,
	    1u, 0u, 0u, 0u, 0u, 0u), GTA4L_GPU_INVALID);
	CHECK_EQ(gta4l_gpu_emit_2d_fill(NULL, 0xa0020000ull, 512u, 0u, 0u, 1u,
	    1u, 0u, 0u, 0u, 0u, 0u), GTA4L_GPU_INVALID);
	CHECK_EQ(gta4l_gpu_emit_event(&ring, GTA4L_PC_CCU_INVALIDATE_COLOR, 0u),
	    GTA4L_GPU_OK);
	CHECK_EQ(words[ring.wptr - 2u], gta4l_pm4_type7(GTA4L_CP_EVENT_WRITE, 1u));
	CHECK_EQ(gta4l_gpu_emit_reg_writes(&ring, 0x100u, words, 17u),
	    GTA4L_GPU_INVALID);
	/* Surfaces: inside the pool, GOP window inside the SMMU window. */
	CHECK(GTA4L_GPU_POOL_SURFACE >= GTA4L_GPU_POOL_TEST + 0x1000u);
	CHECK(GTA4L_GPU_POOL_SURFACE + GTA4L_GPU_SURFACE_PITCH *
	    GTA4L_GPU_SURFACE_H <= GTA4L_GPU_POOL_BYTES);
	CHECK(GTA4L_GPU_GOP_IOVA >= GTA4L_GPU_IOVA_BASE + GTA4L_GPU_POOL_BYTES);
	CHECK((uint64_t)GTA4L_GPU_GOP_IOVA + GTA4L_GPU_GOP_MAP_BYTES <=
	    (uint64_t)GTA4L_WIFI_SMMU_IOVA_BASE + GTA4L_WIFI_SMMU_DMA_MAX_BYTES);
	CHECK((GTA4L_GPU_GOP_PITCH & 63u) == 0u);
}

static void
test_ring_ib_unmap(void)
{
	static uint32_t words[64];
	static struct gta4l_wifi_smmu_tables t;
	uint64_t l3[GTA4L_WIFI_SMMU_L3_PAGES] = { 0x3000u, 0x4000u, 0x5000u,
	    0x6000u };
	struct gta4l_gpu_ring ring;

	gta4l_gpu_ring_init(&ring, words, 64u);
	ring.wptr = 50u;
	CHECK_EQ(gta4l_gpu_ring_reserve(&ring, 10u), 0);
	CHECK_EQ(ring.wptr, 50u);
	CHECK_EQ(gta4l_gpu_ring_reserve(&ring, 16u), 1);
	CHECK_EQ(ring.wptr, 0u);
	/* One NOP covers dwords 50..63 so the CP wraps to 0. */
	CHECK_EQ(words[50], gta4l_pm4_type7(GTA4L_CP_NOP, 13u));
	CHECK_EQ(words[63], 0u);
	ring.wptr = 63u;
	CHECK_EQ(gta4l_gpu_ring_reserve(&ring, 2u), 1);
	CHECK_EQ(words[63], gta4l_pm4_type7(GTA4L_CP_NOP, 0u));
	ring.wptr = 64u;
	CHECK_EQ(gta4l_gpu_ring_reserve(&ring, 2u), 1);
	CHECK_EQ(ring.wptr, 0u);
	CHECK_EQ(gta4l_gpu_ring_reserve(&ring, 64u), GTA4L_GPU_INVALID);
	CHECK_EQ(gta4l_gpu_ring_reserve(&ring, 0u), GTA4L_GPU_INVALID);
	CHECK_EQ(gta4l_gpu_ring_reserve(NULL, 1u), GTA4L_GPU_INVALID);

	gta4l_gpu_ring_init(&ring, words, 64u);
	CHECK_EQ(gta4l_gpu_emit_indirect(&ring, 0xa0200000ull, 40u),
	    GTA4L_GPU_OK);
	CHECK_EQ(words[0], gta4l_pm4_type7(GTA4L_CP_INDIRECT_BUFFER, 3u));
	CHECK_EQ(words[1], 0xa0200000u);
	CHECK_EQ(words[2], 0u);
	CHECK_EQ(words[3], 40u);
	CHECK_EQ(gta4l_gpu_emit_indirect(&ring, 0xa0200002ull, 4u),
	    GTA4L_GPU_INVALID);
	CHECK_EQ(gta4l_gpu_emit_indirect(&ring, 0xa0200000ull, 0u),
	    GTA4L_GPU_INVALID);
	CHECK_EQ(gta4l_gpu_emit_indirect(&ring, 0xa0200000ull, 0x100000u),
	    GTA4L_GPU_INVALID);

	CHECK_EQ(gta4l_wifi_smmu_init(&t, 0x1000u, 0x2000u, l3), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_smmu_map(&t, 0xa0200000u, 0x90000000ull, 0x3000u,
	    0u), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_gpu_smmu_unmap(&t, 0xa0201000u, 0x1000u), 1);
	CHECK_EQ(t.l3[1][1], 0u);
	CHECK((t.l3[1][0] & 1u) != 0u && (t.l3[1][2] & 1u) != 0u);
	/* An unmapped leaf is refused; nothing else changes. */
	CHECK_EQ(gta4l_gpu_smmu_unmap(&t, 0xa0200000u, 0x2000u), -1);
	CHECK((t.l3[1][0] & 1u) != 0u);
	CHECK_EQ(gta4l_gpu_mode_supported(5u), 1);
	CHECK_EQ(gta4l_gpu_mode_supported(7u), 0);
}

int
main(int argc, char **argv)
{
	if (argc == 3 && strcmp(argv[1], "--verify-dir") == 0) {
		return verify_dir(argv[2]);
	}
	test_interpreter();
	test_power();
	test_hwinit();
	test_pm4();
	test_smmu_scm_fw();
	test_allow_exec();
	test_2d();
	test_ring_ib_unmap();
	printf("PASS gta4l gpu hw (%u checks)\n", checks);
	return 0;
}
