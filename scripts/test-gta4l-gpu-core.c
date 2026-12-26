/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit tests for the portable gta4l Adreno 610 GPU G1 core. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "Gta4lGpuCore.h"
#include "Gta4lWifiCore.h"

#define CHECK(x) do { \
	if (!(x)) { \
		fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); \
		exit(1); \
	} \
	checks++; \
} while (0)

#define CHECK_EQ(a, b) do { \
	if ((a) != (b)) { \
		fprintf(stderr, "%s:%d: %s != %s (0x%llx != 0x%llx)\n", \
		    __FILE__, __LINE__, #a, #b, (unsigned long long)(a), \
		    (unsigned long long)(b)); \
		exit(1); \
	} \
	checks++; \
} while (0)

static unsigned checks;

static void
test_branch_gdsc(void)
{
	struct gta4l_gpu_branch branch;
	struct gta4l_gpu_gdsc gdsc;

	gta4l_gpu_branch_decode(0x80000000u, &branch);
	CHECK_EQ(branch.enabled, 0u);
	CHECK_EQ(branch.running, 0u);
	gta4l_gpu_branch_decode(0x00000001u, &branch);
	CHECK_EQ(branch.enabled, 1u);
	CHECK_EQ(branch.running, 1u);
	CHECK_EQ(branch.hwcg, 0u);
	gta4l_gpu_branch_decode(0x80006003u, &branch);
	CHECK_EQ(branch.enabled, 1u);
	CHECK_EQ(branch.running, 0u);
	CHECK_EQ(branch.hwcg, 1u);
	CHECK_EQ(branch.force_core, 1u);
	CHECK_EQ(branch.force_periph, 1u);
	gta4l_gpu_branch_decode(0u, NULL);

	/* Votable CX: PWR_ON comes from GDS_HW_CTRL, not the GDSCR. */
	gta4l_gpu_gdsc_decode(0x80000001u, 0u, &gdsc);
	CHECK_EQ(gdsc.on, 0u);
	CHECK_EQ(gdsc.sw_collapse, 1u);
	gta4l_gpu_gdsc_decode(0x00000002u, 0x80000000u, &gdsc);
	CHECK_EQ(gdsc.on, 1u);
	CHECK_EQ(gdsc.sw_collapse, 0u);
	CHECK_EQ(gdsc.hw_control, 1u);
	gta4l_gpu_gdsc_decode(0u, 0u, NULL);
}

static void
test_pll_rcg(void)
{
	struct gta4l_gpu_pll pll;
	struct gta4l_gpu_rcg rcg;
	const uint32_t locked = GTA4L_GPU_PLL_MODE_LOCK_DET |
	    GTA4L_GPU_PLL_MODE_RESET_N | GTA4L_GPU_PLL_MODE_BYPASSNL |
	    GTA4L_GPU_PLL_MODE_OUTCTRL;

	/* gpucc-sm6115.c PLL0 1200 MHz and PLL1 640 MHz configurations. */
	gta4l_gpu_pll_decode(locked, GTA4L_GPU_PLL0_L, 0u,
	    GTA4L_GPU_PLL0_ALPHA_U, GTA4L_GPU_PLL_USER_ALPHA_EN, &pll);
	CHECK_EQ(pll.rate_hz, 1200000000ull);
	CHECK_EQ(pll.locked, 1u);
	CHECK_EQ(pll.running, 1u);
	CHECK_EQ(pll.reset_n, 1u);
	CHECK_EQ(pll.bypass_off, 1u);
	CHECK_EQ(pll.alpha40, 0x8000000000ull);
	gta4l_gpu_pll_decode(locked, GTA4L_GPU_PLL1_L, GTA4L_GPU_PLL1_ALPHA,
	    GTA4L_GPU_PLL1_ALPHA_U, GTA4L_GPU_PLL_USER_ALPHA_EN, &pll);
	CHECK_EQ(pll.rate_hz, 639999999ull);
	/* Alpha ignored without ALPHA_EN. */
	gta4l_gpu_pll_decode(locked, GTA4L_GPU_PLL1_L, GTA4L_GPU_PLL1_ALPHA,
	    GTA4L_GPU_PLL1_ALPHA_U, 0u, &pll);
	CHECK_EQ(pll.rate_hz, 633600000ull);
	CHECK_EQ(pll.alpha_en, 0u);
	/* Vote-FSM PLL: output gated by hardware, ACTIVE reports it. */
	gta4l_gpu_pll_decode(GTA4L_GPU_PLL_MODE_LOCK_DET |
	    GTA4L_GPU_PLL_MODE_ACTIVE | GTA4L_GPU_PLL_MODE_VOTE_FSM_ENA,
	    GTA4L_GPU_PLL0_L, 0u, 0u, 0u, &pll);
	CHECK_EQ(pll.running, 1u);
	CHECK_EQ(pll.vote_fsm, 1u);
	CHECK_EQ(pll.outctrl, 0u);
	/* Unlocked or unprogrammed PLLs. */
	gta4l_gpu_pll_decode(GTA4L_GPU_PLL_MODE_OUTCTRL, GTA4L_GPU_PLL0_L, 0u,
	    0u, 0u, &pll);
	CHECK_EQ(pll.running, 0u);
	gta4l_gpu_pll_decode(0u, 0u, 0xffffffffu, 0xffu,
	    GTA4L_GPU_PLL_USER_ALPHA_EN, &pll);
	CHECK_EQ(pll.rate_hz, 0ull);
	CHECK_EQ(gta4l_gpu_pll_rate(0xffffu, 0xffffffffffull, 1),
	    (uint64_t)GTA4L_GPU_XO_HZ * 0xffffu +
	    (((uint64_t)GTA4L_GPU_XO_HZ * 0xffffffffull) >> 32));
	gta4l_gpu_pll_decode(0u, 0u, 0u, 0u, 0u, NULL);

	/* 320 MHz OPP: PLL1 aux (640 MHz) / 2. */
	gta4l_gpu_gfx3d_rcg_decode(GTA4L_GPU_RCG_CMD_ROOT_EN,
	    (3u << 8) | 3u, 1200000000ull, 640000000ull, &rcg);
	CHECK_EQ(rcg.src, 3u);
	CHECK_EQ(rcg.div_raw, 3u);
	CHECK_EQ(rcg.root_on, 1u);
	CHECK_EQ(rcg.root_en, 1u);
	CHECK_EQ(rcg.rate_hz, 320000000ull);
	/* 600 MHz OPP: PLL0 aux2 (1200 MHz) / 2. */
	gta4l_gpu_gfx3d_rcg_decode(0u, (2u << 8) | 3u, 1200000000ull,
	    640000000ull, &rcg);
	CHECK_EQ(rcg.rate_hz, 600000000ull);
	/* XO with the divider bypassed; root off. */
	gta4l_gpu_gfx3d_rcg_decode(GTA4L_GPU_RCG_CMD_ROOT_OFF |
	    GTA4L_GPU_RCG_CMD_UPDATE, 0u, 0u, 0u, &rcg);
	CHECK_EQ(rcg.rate_hz, (uint64_t)GTA4L_GPU_XO_HZ);
	CHECK_EQ(rcg.root_on, 0u);
	CHECK_EQ(rcg.update_pending, 1u);
	/* GPLL0 and an unmodelled source. */
	gta4l_gpu_gfx3d_rcg_decode(0u, (5u << 8) | 1u, 0u, 0u, &rcg);
	CHECK_EQ(rcg.rate_hz, 600000000ull);
	gta4l_gpu_gfx3d_rcg_decode(0u, (1u << 8) | 1u, 0u, 0u, &rcg);
	CHECK_EQ(rcg.parent_hz, 0ull);
	CHECK_EQ(rcg.rate_hz, 0ull);
	/* Unpowered PLL parent reported as 0, not as a guessed rate. */
	gta4l_gpu_gfx3d_rcg_decode(0u, (3u << 8) | 3u, 0u, 0u, &rcg);
	CHECK_EQ(rcg.rate_hz, 0ull);

	/* gpu_cc_gmu_clk_src 200 MHz = GPLL0 / 3. */
	gta4l_gpu_gmu_rcg_decode(0u, (5u << 8) | 5u, 0u, 0u, &rcg);
	CHECK_EQ(rcg.rate_hz, 200000000ull);
	gta4l_gpu_gmu_rcg_decode(0u, (6u << 8), 0u, 0u, &rcg);
	CHECK_EQ(rcg.rate_hz, 300000000ull);
	gta4l_gpu_gmu_rcg_decode(0u, (1u << 8) | 1u, 1200000000ull, 0u, &rcg);
	CHECK_EQ(rcg.rate_hz, 1200000000ull);
	gta4l_gpu_gmu_rcg_decode(0u, (3u << 8), 0u, 640000000ull, &rcg);
	CHECK_EQ(rcg.rate_hz, 640000000ull);
	gta4l_gpu_gmu_rcg_decode(0u, 0u, 0u, 0u, NULL);
	gta4l_gpu_gfx3d_rcg_decode(0u, 0u, 0u, 0u, NULL);
}

static void
power_on(struct gta4l_gpu_power *power)
{
	memset(power, 0, sizeof(*power));
	power->gpucc_valid = 1u;
	power->cx_gds_hw_ctrl = GTA4L_GPU_GDSC_PWR_ON;
	power->gx_gdscr = GTA4L_GPU_GDSC_PWR_ON;
	/* Every CBCR running (CLK_OFF clear). */
	power->gcc_cfg_ahb = 1u;
	power->gcc_memnoc_gfx = 1u;
	power->gcc_snoc_dvm_gfx = 1u;
	power->gcc_bimc_gpu_axi = 1u;
	power->cc_ahb = 1u;
	power->cc_smmu_vote = 1u;
	power->cc_gx_gfx3d = 1u;
	power->cc_cx_gfx3d = 1u;
	power->cc_cx_gmu = 1u;
	power->cc_cxo = 1u;
}

static void
test_gates(void)
{
	struct gta4l_gpu_power power;
	static const struct {
		size_t offset;
		uint32_t smmu;
		uint32_t core;
	} each[] = {
		{ offsetof(struct gta4l_gpu_power, gcc_cfg_ahb),
		    GTA4L_GPU_NEED_GCC_CFG_AHB, GTA4L_GPU_NEED_GCC_CFG_AHB },
		{ offsetof(struct gta4l_gpu_power, gcc_memnoc_gfx),
		    GTA4L_GPU_NEED_GCC_MEMNOC, GTA4L_GPU_NEED_GCC_MEMNOC },
		{ offsetof(struct gta4l_gpu_power, gcc_snoc_dvm_gfx),
		    GTA4L_GPU_NEED_GCC_SNOC_DVM, 0u },
		{ offsetof(struct gta4l_gpu_power, gcc_bimc_gpu_axi),
		    0u, GTA4L_GPU_NEED_GCC_BIMC_AXI },
		{ offsetof(struct gta4l_gpu_power, cc_ahb),
		    GTA4L_GPU_NEED_CC_AHB, GTA4L_GPU_NEED_CC_AHB },
		{ offsetof(struct gta4l_gpu_power, cc_smmu_vote),
		    GTA4L_GPU_NEED_CC_SMMU_VOTE, 0u },
		{ offsetof(struct gta4l_gpu_power, cc_gx_gfx3d),
		    0u, GTA4L_GPU_NEED_CC_GX_GFX3D },
		{ offsetof(struct gta4l_gpu_power, cc_cx_gmu),
		    0u, GTA4L_GPU_NEED_CC_CX_GMU },
		{ offsetof(struct gta4l_gpu_power, cc_cxo),
		    0u, GTA4L_GPU_NEED_CC_CXO },
	};
	size_t i;

	CHECK_EQ(gta4l_gpu_gpucc_gate(GTA4L_GPU_CBCR_CLK_OFF |
	    GTA4L_GPU_CBCR_ENABLE), GTA4L_GPU_NEED_GCC_CFG_AHB);
	CHECK_EQ(gta4l_gpu_gpucc_gate(GTA4L_GPU_CBCR_ENABLE), 0u);
	CHECK_EQ(gta4l_gpu_smmu_gate(NULL), ~0u);
	CHECK_EQ(gta4l_gpu_core_gate(NULL), ~0u);

	/* Boot state with every CBCR reading CLK_OFF and GPUCC unread. */
	memset(&power, 0, sizeof(power));
	power.gcc_cfg_ahb = GTA4L_GPU_CBCR_CLK_OFF;
	CHECK_EQ(gta4l_gpu_smmu_gate(&power),
	    GTA4L_GPU_NEED_GCC_CFG_AHB | GTA4L_GPU_NEED_GPUCC_READ);
	CHECK_EQ(gta4l_gpu_core_gate(&power),
	    GTA4L_GPU_NEED_GCC_CFG_AHB | GTA4L_GPU_NEED_GPUCC_READ);

	power_on(&power);
	CHECK_EQ(gta4l_gpu_smmu_gate(&power), 0u);
	CHECK_EQ(gta4l_gpu_core_gate(&power), 0u);
	/* cx_gfx3d is logged but is not a read requirement. */
	power.cc_cx_gfx3d = GTA4L_GPU_CBCR_CLK_OFF;
	CHECK_EQ(gta4l_gpu_core_gate(&power), 0u);

	power_on(&power);
	power.cx_gds_hw_ctrl = 0u;
	power.cx_gdscr = GTA4L_GPU_GDSC_PWR_ON;	/* not the status register */
	CHECK_EQ(gta4l_gpu_smmu_gate(&power), GTA4L_GPU_NEED_CX_GDSC);
	CHECK_EQ(gta4l_gpu_core_gate(&power), GTA4L_GPU_NEED_CX_GDSC);
	power_on(&power);
	power.gx_gdscr = 0u;
	CHECK_EQ(gta4l_gpu_smmu_gate(&power), 0u);
	CHECK_EQ(gta4l_gpu_core_gate(&power), GTA4L_GPU_NEED_GX_GDSC);
	power_on(&power);
	power.gpucc_valid = 0u;
	CHECK_EQ(gta4l_gpu_smmu_gate(&power), GTA4L_GPU_NEED_GPUCC_READ);
	CHECK_EQ(gta4l_gpu_core_gate(&power), GTA4L_GPU_NEED_GPUCC_READ);

	for (i = 0u; i < sizeof(each) / sizeof(each[0]); i++) {
		power_on(&power);
		*(uint32_t *)(void *)((unsigned char *)&power +
		    each[i].offset) = GTA4L_GPU_CBCR_CLK_OFF |
		    GTA4L_GPU_CBCR_ENABLE;
		CHECK_EQ(gta4l_gpu_smmu_gate(&power), each[i].smmu);
		CHECK_EQ(gta4l_gpu_core_gate(&power), each[i].core);
	}
}

static void
test_speed_opp(void)
{
	static const struct {
		uint32_t fuse;
		uint32_t bin;
		uint32_t known;
		uint32_t opps;
		uint32_t max_hz;
	} cases[] = {
		{ 0u, 0u, 1u, 7u, 980000000u },
		{ 206u, 1u, 1u, 7u, 980000000u },
		{ 200u, 2u, 1u, 7u, 950000000u },
		{ 157u, 3u, 1u, 4u, 745000000u },
		{ 127u, 4u, 1u, 3u, 600000000u },
		{ 1u, GTA4L_GPU_SPEED_BIN_UNKNOWN, 0u, 7u, 980000000u },
		{ 255u, GTA4L_GPU_SPEED_BIN_UNKNOWN, 0u, 7u, 980000000u },
	};
	const struct gta4l_gpu_opp *opp;
	struct gta4l_gpu_speed speed;
	size_t count = 0u;
	size_t i;

	opp = gta4l_gpu_opp_table(&count);
	CHECK(opp != NULL);
	CHECK_EQ(count, (size_t)GTA4L_GPU_OPP_COUNT);
	CHECK(gta4l_gpu_opp_table(NULL) == opp);
	CHECK_EQ(opp[0].hz, 320000000u);
	CHECK_EQ(opp[0].rpm_level, 64u);
	CHECK(strcmp(opp[0].corner, "low_svs") == 0);
	CHECK_EQ(opp[0].source, 3u);
	CHECK_EQ(opp[2].source, 2u);
	CHECK_EQ(opp[6].supported_hw, 0x04u);
	CHECK_EQ(opp[7].hz, 980000000u);
	CHECK_EQ(opp[7].rpm_level, 416u);
	for (i = 1u; i < count; i++) {
		CHECK(opp[i].hz > opp[i - 1u].hz);
		CHECK(opp[i].rpm_level >= opp[i - 1u].rpm_level);
		CHECK((opp[i].supported_hw & ~0x1fu) == 0u);
	}

	/* The 16-bit cell at 0x6006 sits in the top half of word 0x6004. */
	CHECK_EQ(gta4l_gpu_speed_fuse((206u << 5) << 16), 206u);
	CHECK_EQ(gta4l_gpu_speed_fuse(0x0000ffffu), 0u);
	CHECK_EQ(gta4l_gpu_speed_fuse(0xffffffffu), 0xffu);
	CHECK_EQ(gta4l_gpu_speed_fuse(0x001f0000u), 0u);
	CHECK_EQ(gta4l_gpu_speed_fuse(0x00200000u), 1u);
	for (i = 0u; i < sizeof(cases) / sizeof(cases[0]); i++) {
		gta4l_gpu_speed_decode(cases[i].fuse, &speed);
		CHECK_EQ(speed.fuse, cases[i].fuse);
		CHECK_EQ(speed.bin, cases[i].bin);
		CHECK_EQ(speed.known, cases[i].known);
		CHECK_EQ(speed.opp_count, cases[i].opps);
		CHECK_EQ(speed.max_hz, cases[i].max_hz);
		CHECK_EQ(speed.supported_hw, cases[i].known != 0u ?
		    1u << cases[i].bin : 1u);
	}
	gta4l_gpu_speed_decode(0u, NULL);
	CHECK_EQ(gta4l_gpu_pll_rate(GTA4L_GPU_PLL0_TEST_L,
	    ((uint64_t)GTA4L_GPU_PLL0_TEST_ALPHA_U << 32) | GTA4L_GPU_PLL0_TEST_ALPHA, 1), 1490000000u);
	for (i = 0; i < 256u; i++) {
		gta4l_gpu_speed_decode(i, &speed);
		CHECK_EQ(gta4l_gpu_test_745_allowed(speed.known ? speed.supported_hw : 0u, 256, 699, 700),
		    i == 0 || i == 206 || i == 200 || i == 157);
	}
	CHECK(!gta4l_gpu_test_745_allowed(3, 416, 500, 700));
	CHECK(!gta4l_gpu_test_745_allowed(4, 255, 500, 700));
	CHECK(!gta4l_gpu_test_745_allowed(4, 416, -1, 700));
	CHECK(!gta4l_gpu_test_745_allowed(4, 416, 700, 700));
	CHECK(!gta4l_gpu_test_745_allowed(4, 416, 500, 500));
	CHECK(!gta4l_gpu_test_745_allowed(4, 416, 500, 701));
	CHECK(gta4l_gpu_clock_allowed(820u, 4u, 320u, 500, 700));
	CHECK(gta4l_gpu_clock_allowed(900u, 4u, 384u, 500, 700));
	CHECK(gta4l_gpu_clock_allowed(950u, 4u, 416u, 500, 700));
	CHECK(!gta4l_gpu_clock_allowed(950u, 2u, 416u, 500, 700));
	CHECK(!gta4l_gpu_clock_allowed(900u, 4u, 383u, 500, 700));
	CHECK(!gta4l_gpu_clock_allowed(820u, 4u, 319u, 500, 700));
	CHECK(!gta4l_gpu_clock_allowed(950u, 4u, 415u, 500, 700));
	CHECK(!gta4l_gpu_clock_allowed(980u, 4u, 416u, 500, 700));
	CHECK(!gta4l_gpu_clock_allowed(465u, 4u, 416u, 500, 700));
}

static void
test_smmu(void)
{
	struct gta4l_gpu_smmu_id id;
	struct gta4l_gpu_smmu_s2cr s2cr;
	/* MMU-500 shaped: S1/S2/NTS/SMS, 8 irpts, 32 SMRs; 8 pages of 4 KiB
	 * per half, 8 context banks; IAS/OAS 36, UBS 36, 4 KiB tables. */
	const uint32_t id0 = (1u << 30) | (1u << 29) | (1u << 28) |
	    (1u << 27) | (8u << 16) | 32u;
	const uint32_t id1 = (2u << 28) | 8u;
	const uint32_t id2 = (1u << 12) | (1u << 8) | (1u << 4) | 1u;
	uint32_t i;

	for (i = 0u; i < 8u; i++) {
		static const uint32_t bits[8] = { 32, 36, 40, 42, 44, 48, 48,
		    48 };
		CHECK_EQ(gta4l_gpu_smmu_size_bits(i), bits[i]);
	}
	CHECK_EQ(gta4l_gpu_smmu_size_bits(0x10u), 32u);

	CHECK_EQ(gta4l_gpu_smmu_decode(id0, id1, id2, GTA4L_GPU_SMMU_SIZE,
	    &id), GTA4L_GPU_OK);
	CHECK_EQ(id.layout_valid, 1u);
	CHECK_EQ(id.nsmrg, 32u);
	CHECK_EQ(id.numcb, 8u);
	CHECK_EQ(id.numirpt, 8u);
	CHECK_EQ(id.numpage, 8u);
	CHECK_EQ(id.pgshift, 12u);
	CHECK_EQ(id.ias_bits, 36u);
	CHECK_EQ(id.oas_bits, 36u);
	CHECK_EQ(id.ubs_bits, 36u);
	CHECK_EQ(id.s1ts, 1u);
	CHECK_EQ(id.s2ts, 1u);
	CHECK_EQ(id.nts, 1u);
	CHECK_EQ(id.sms, 1u);
	CHECK_EQ(id.exids, 0u);
	CHECK_EQ(id.ptfs_4k, 1u);
	CHECK_EQ(id.va_fits, 1u);
	CHECK_EQ(id.gr1_offset, 0x1000u);
	CHECK_EQ(id.cb_offset, 0x8000u);
	CHECK_EQ(gta4l_gpu_smmu_cb_base(&id, 0u), 0x8000u);
	CHECK_EQ(gta4l_gpu_smmu_cb_base(&id, 7u), 0xf000u);
	CHECK_EQ(gta4l_gpu_smmu_cb_base(&id, 8u), 0u);
	CHECK_EQ(gta4l_gpu_smmu_cb_base(NULL, 0u), 0u);

	/* Geometry larger than the 64 KiB window, or inconsistent. */
	CHECK_EQ(gta4l_gpu_smmu_decode(id0, id1, id2, 0x8000u, &id),
	    GTA4L_GPU_INVALID);
	CHECK_EQ(id.layout_valid, 0u);
	CHECK_EQ(gta4l_gpu_smmu_cb_base(&id, 0u), 0u);
	CHECK_EQ(gta4l_gpu_smmu_decode(id0, id1 | (1u << 31), id2,
	    GTA4L_GPU_SMMU_SIZE, &id), GTA4L_GPU_INVALID);
	CHECK_EQ(id.pgshift, 16u);
	CHECK_EQ(gta4l_gpu_smmu_decode(id0, (2u << 28) | 9u, id2,
	    GTA4L_GPU_SMMU_SIZE, &id), GTA4L_GPU_INVALID);
	CHECK_EQ(gta4l_gpu_smmu_decode(id0 & ~0xffu, id1, id2,
	    GTA4L_GPU_SMMU_SIZE, &id), GTA4L_GPU_INVALID);
	CHECK_EQ(gta4l_gpu_smmu_decode(id0 | 0xffu, id1, id2,
	    GTA4L_GPU_SMMU_SIZE, &id), GTA4L_GPU_INVALID);
	CHECK_EQ(gta4l_gpu_smmu_decode(id0, id1 & ~0xffu, id2,
	    GTA4L_GPU_SMMU_SIZE, &id), GTA4L_GPU_INVALID);
	CHECK_EQ(gta4l_gpu_smmu_decode(0xffffffffu, 0xffffffffu, 0xffffffffu,
	    0xffffffffu, &id), GTA4L_GPU_INVALID);
	CHECK_EQ(gta4l_gpu_smmu_decode(id0, id1, id2, GTA4L_GPU_SMMU_SIZE,
	    NULL), GTA4L_GPU_INVALID);
	/* Capabilities are reported, not used to reject the geometry. */
	CHECK_EQ(gta4l_gpu_smmu_decode(id0 & ~(1u << 30), id1,
	    id2 & ~(1u << 12), GTA4L_GPU_SMMU_SIZE, &id), GTA4L_GPU_OK);
	CHECK_EQ(id.s1ts, 0u);
	CHECK_EQ(id.ptfs_4k, 0u);

	/* <&adreno_smmu 0 1>: SID 0 with mask 1 matches streams 0 and 1. */
	CHECK(gta4l_gpu_smmu_smr_matches(GTA4L_GPU_SMMU_SMR_VALID |
	    (1u << 16), 0u, 0, 0u));
	CHECK(gta4l_gpu_smmu_smr_matches(GTA4L_GPU_SMMU_SMR_VALID |
	    (1u << 16), 0u, 0, 1u));
	CHECK(!gta4l_gpu_smmu_smr_matches(GTA4L_GPU_SMMU_SMR_VALID |
	    (1u << 16), 0u, 0, 2u));
	CHECK(!gta4l_gpu_smmu_smr_matches(1u << 16, 0u, 0, 0u));
	CHECK(!gta4l_gpu_smmu_smr_matches(GTA4L_GPU_SMMU_SMR_VALID | 0x1a0u,
	    0u, 0, 0u));
	CHECK(gta4l_gpu_smmu_smr_matches(GTA4L_GPU_SMMU_SMR_VALID | 0x1a0u,
	    0u, 0, 0x1a0u));
	/* Without EXIDS the valid bit is not a mask bit. */
	CHECK(!gta4l_gpu_smmu_smr_matches(GTA4L_GPU_SMMU_SMR_VALID, 0u, 0,
	    0x8000u));
	/* EXIDS: validity moves to S2CR and the mask is 16 bits wide. */
	CHECK(!gta4l_gpu_smmu_smr_matches(0x80000000u, 0u, 1, 0x8000u));
	CHECK(gta4l_gpu_smmu_smr_matches(0x80000000u,
	    GTA4L_GPU_SMMU_S2CR_EXIDVALID, 1, 0x8000u));
	CHECK(gta4l_gpu_smmu_smr_matches(0x00010000u,
	    GTA4L_GPU_SMMU_S2CR_EXIDVALID, 1, 1u));

	gta4l_gpu_smmu_s2cr_decode(0x00010007u, &s2cr);
	CHECK_EQ(s2cr.type, 1u);
	CHECK_EQ(s2cr.cbndx, 7u);
	gta4l_gpu_smmu_s2cr_decode(0x00000000u, &s2cr);
	CHECK_EQ(s2cr.type, 0u);
	CHECK_EQ(s2cr.cbndx, 0u);
	gta4l_gpu_smmu_s2cr_decode(0u, NULL);
}

static void
test_scm_mode(void)
{
	struct gta4l_gpu_scm_call call;
	struct gta4l_wifi_scm_call wifi;

	gta4l_gpu_scm_pas_supported(GTA4L_GPU_PAS_ID, &call);
	CHECK_EQ(call.function, 0x42000207ull);
	CHECK_EQ(call.arginfo, 1ull);
	CHECK_EQ(call.args[0], 13ull);
	CHECK_EQ(call.args[1], 0ull);
	gta4l_gpu_scm_is_call_available(GTA4L_GPU_SCM_SVC_PIL,
	    GTA4L_GPU_SCM_PAS_IS_SUPPORTED, &call);
	CHECK_EQ(call.function, 0xc2000601ull);
	CHECK_EQ(call.args[0], 0x02000207ull);
	/* Byte-identical to the hardware-verified Wi-Fi W1 builders. */
	gta4l_wifi_scm_is_call_available(GTA4L_WIFI_SCM_SVC_PIL,
	    GTA4L_WIFI_SCM_PAS_IS_SUPPORTED, &wifi);
	CHECK(memcmp(&call, &wifi, sizeof(call)) == 0);
	gta4l_gpu_scm_pas_supported(GTA4L_GPU_PAS_ID, &call);
	gta4l_wifi_scm_pas_supported(13u, &wifi);
	CHECK(memcmp(&call, &wifi, sizeof(call)) == 0);
	CHECK_EQ(gta4l_gpu_scm_function(2u, 2u, 7u, 1),
	    gta4l_wifi_scm_function(2u, 2u, 7u, 1));
	CHECK_EQ(gta4l_gpu_scm_result_supported(0, 1u), 1);
	CHECK_EQ(gta4l_gpu_scm_result_supported(0, 0u), 0);
	CHECK_EQ(gta4l_gpu_scm_result_supported(-1, 1u), 0);
	gta4l_gpu_scm_pas_supported(0u, NULL);
	gta4l_gpu_scm_is_call_available(0u, 0u, NULL);

	CHECK_EQ(gta4l_gpu_mode_supported(0u), 0);
	CHECK_EQ(gta4l_gpu_mode_supported(1u), 1);
	CHECK_EQ(gta4l_gpu_mode_supported(2u), 1);
	CHECK_EQ(gta4l_gpu_mode_supported(3u), 1);
	CHECK_EQ(gta4l_gpu_mode_supported(4u), 1);
	CHECK_EQ(gta4l_gpu_mode_supported(5u), 1);
	CHECK_EQ(gta4l_gpu_mode_supported(6u), 1);
	CHECK_EQ(gta4l_gpu_mode_supported(7u), 0);
	CHECK_EQ(gta4l_gpu_mode_supported(0xffffffffu), 0);

	CHECK_EQ(GTA4L_GPU_ZAP_BASE + GTA4L_GPU_ZAP_SIZE, 0x55617000u);
	CHECK(GTA4L_GPU_ZAP_BASE != GTA4L_GPU_ZAP_MAINLINE_BASE);
	CHECK_EQ(GTA4L_GPU_REG_RBBM_STATUS, 0x840u);
	CHECK_EQ(GTA4L_GPU_REG_CP_SQE_INSTR_BASE, 0x20c0u);
}

static uint64_t fuzz_state = 0x4754414c34474755ull;

static uint32_t
fuzz32(void)
{
	fuzz_state = fuzz_state * 6364136223846793005ull +
	    1442695040888963407ull;
	return (uint32_t)(fuzz_state >> 32);
}

static void
test_fuzz(void)
{
	unsigned int round;

	for (round = 0u; round < 200000u; round++) {
		struct gta4l_gpu_smmu_id id;
		struct gta4l_gpu_pll pll;
		struct gta4l_gpu_rcg rcg;
		struct gta4l_gpu_speed speed;
		uint32_t window = (round & 1u) != 0u ? GTA4L_GPU_SMMU_SIZE :
		    fuzz32();
		int status = gta4l_gpu_smmu_decode(fuzz32(), fuzz32(), fuzz32(),
		    window, &id);

		if (status == GTA4L_GPU_OK) {
			uint32_t cb;

			if (id.layout_valid != 1u || id.numcb == 0u) {
				CHECK(0);
			}
			for (cb = 0u; cb < id.numcb; cb++) {
				uint32_t base = gta4l_gpu_smmu_cb_base(&id, cb);

				/* Every CB register read stays inside the map. */
				if (base == 0u || (uint64_t)base +
				    GTA4L_GPU_SMMU_CB_FSYNR0 + 4u > window ||
				    id.gr1_offset + GTA4L_GPU_SMMU_GR1_CBA2R(cb) +
				    4u > window) {
					CHECK(0);
				}
			}
			if (GTA4L_GPU_SMMU_REG_S2CR(id.nsmrg - 1u) + 4u > window) {
				CHECK(0);
			}
		} else if (status != GTA4L_GPU_INVALID || id.layout_valid != 0u) {
			CHECK(0);
		}
		gta4l_gpu_pll_decode(fuzz32(), fuzz32(), fuzz32(), fuzz32(),
		    fuzz32(), &pll);
		gta4l_gpu_gfx3d_rcg_decode(fuzz32(), fuzz32(), 1200000000ull,
		    640000000ull, &rcg);
		if (rcg.rate_hz > 1200000000ull) {
			CHECK(0);
		}
		gta4l_gpu_speed_decode(gta4l_gpu_speed_fuse(fuzz32()), &speed);
		if (speed.max_hz < 600000000u || speed.opp_count < 3u) {
			CHECK(0);
		}
		(void)gta4l_gpu_smmu_smr_matches(fuzz32(), fuzz32(),
		    (int)(fuzz32() & 1u), fuzz32() & 0xffffu);
	}
	checks++;
}

int
main(void)
{
	test_branch_gdsc();
	test_pll_rcg();
	test_gates();
	test_speed_opp();
	test_smmu();
	test_scm_mode();
	test_fuzz();
	printf("PASS gta4l gpu core (%u checks)\n", checks);
	return 0;
}
