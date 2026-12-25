// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * Portable gta4l Adreno 610 G2/G3 hardware programs. See Gta4lGpuHw.h and
 * docs/gpu-audit.md section 9.
 */
#include "Gta4lGpuHw.h"

#include <string.h>

/* ---- Step interpreter ---------------------------------------------------- */
int
gta4l_gpu_run_steps(const struct gta4l_gpu_mmio *mmio,
    const struct gta4l_gpu_step *steps, size_t count,
    struct gta4l_gpu_step_result *result)
{
	struct gta4l_gpu_step_result local;
	size_t i = 0u;

	if (result == NULL) {
		result = &local;
	}
	memset(result, 0, sizeof(*result));
	if (mmio == NULL || mmio->read32 == NULL || mmio->write32 == NULL ||
	    mmio->delay_us == NULL || steps == NULL) {
		return GTA4L_GPU_INVALID;
	}
	while (i < count && steps[i].op != GTA4L_GPU_OP_END) {
		const struct gta4l_gpu_step *step = &steps[i];
		uint32_t value;
		uint32_t waited;

		if (step->block >= GTA4L_GPU_BLOCK_COUNT ||
		    (step->offset & 3u) != 0u) {
			result->failed_index = i;
			return GTA4L_GPU_INVALID;
		}
		switch (step->op) {
		case GTA4L_GPU_OP_WRITE:
			mmio->write32(mmio->context, step->block, step->offset,
			    step->value);
			break;
		case GTA4L_GPU_OP_RMW:
			value = mmio->read32(mmio->context, step->block,
			    step->offset);
			mmio->write32(mmio->context, step->block, step->offset,
			    (value & ~step->mask) | (step->value & step->mask));
			break;
		case GTA4L_GPU_OP_READ:
			(void)mmio->read32(mmio->context, step->block,
			    step->offset);
			break;
		case GTA4L_GPU_OP_DELAY:
			mmio->delay_us(mmio->context, step->arg);
			break;
		case GTA4L_GPU_OP_POLL:
			waited = 0u;
			for (;;) {
				value = mmio->read32(mmio->context, step->block,
				    step->offset);
				if ((value & step->mask) == step->value) {
					break;
				}
				if (waited >= step->arg) {
					result->failed_index = i;
					result->last_value = value;
					return GTA4L_GPU_TIMEOUT;
				}
				mmio->delay_us(mmio->context, 1u);
				waited++;
			}
			break;
		case GTA4L_GPU_OP_SKIP_IF:
			value = mmio->read32(mmio->context, step->block,
			    step->offset);
			if ((value & step->mask) == step->value) {
				if (step->arg > count - i - 1u) {
					result->failed_index = i;
					return GTA4L_GPU_INVALID;
				}
				result->skipped += step->arg;
				i += step->arg;
			}
			break;
		default:
			result->failed_index = i;
			return GTA4L_GPU_INVALID;
		}
		result->executed++;
		i++;
	}
	return GTA4L_GPU_OK;
}

/* ---- G2 power-up program ------------------------------------------------- */
#define S_W(b, o, v, n) { GTA4L_GPU_OP_WRITE, (b), 0, (o), 0u, (v), 0u, (n) }
#define S_RMW(b, o, m, v, n) { GTA4L_GPU_OP_RMW, (b), 0, (o), (m), (v), 0u, (n) }
#define S_POLL(b, o, m, v, t, n) { GTA4L_GPU_OP_POLL, (b), 0, (o), (m), (v), (t), (n) }
#define S_DELAY(us, n) { GTA4L_GPU_OP_DELAY, 0, 0, 0u, 0u, 0u, (us), (n) }
#define S_SKIP(b, o, m, v, k, n) { GTA4L_GPU_OP_SKIP_IF, (b), 0, (o), (m), (v), (k), (n) }
#define S_READ(b, o, n) { GTA4L_GPU_OP_READ, (b), 0, (o), 0u, 0u, 0u, (n) }

#define GCC GTA4L_GPU_BLOCK_GCC
#define CC GTA4L_GPU_BLOCK_GPUCC
#define KG GTA4L_GPU_BLOCK_KGSL
#define GW GTA4L_GPU_BLOCK_GMUW

#define CBCR_EN GTA4L_GPU_CBCR_ENABLE
#define CLK_OFF GTA4L_GPU_CBCR_CLK_OFF
#define PLL_ON (GTA4L_GPU_PLL_MODE_OUTCTRL | GTA4L_GPU_PLL_MODE_RESET_N | \
	GTA4L_GPU_PLL_MODE_BYPASSNL | GTA4L_GPU_PLL_MODE_LOCK_DET)
/* gdsc_init(): hardware state machine, EN_REST 2, EN_FEW 8, CLK_DIS 2. */
#define GDSC_INIT_MASK (GTA4L_GPU_GDSC_HW_CONTROL | (1u << 2) | \
	(0xfu << 20) | (0xfu << 16) | (0xfu << 12))
#define GDSC_INIT_VAL ((2u << 20) | (8u << 16) | (2u << 12))
/* USER_CTL: main/aux/aux2 outputs, VCO select [21:20], ALPHA_EN. */
#define PLL_USER_MASK (0x7u | (3u << 20) | GTA4L_GPU_PLL_USER_ALPHA_EN)
#define PLL0_USER_VAL (0x7u | (0u << 20) | GTA4L_GPU_PLL_USER_ALPHA_EN)
#define PLL1_USER_VAL (0x3u | (2u << 20) | GTA4L_GPU_PLL_USER_ALPHA_EN)
#define P0 GTA4L_GPU_CC_PLL0
#define P1 GTA4L_GPU_CC_PLL1

static const struct gta4l_gpu_step power_steps[] = {
	/* GCC: GPU AHB and the GPLL0 sources for GPUCC. */
	S_RMW(GCC, GTA4L_GPU_GCC_GPU_CFG_AHB_CBCR, CBCR_EN, CBCR_EN,
	    "gcc-gpu-cfg-ahb"),
	S_DELAY(10u, "gcc-gpu-cfg-ahb-delay"),
	S_RMW(GCC, GTA4L_GPU_GCC_APCS_CLOCK_BRANCH_ENA,
	    GTA4L_GPU_GCC_ENA_GPU_GPLL0 | GTA4L_GPU_GCC_ENA_GPU_GPLL0_DIV,
	    GTA4L_GPU_GCC_ENA_GPU_GPLL0 | GTA4L_GPU_GCC_ENA_GPU_GPLL0_DIV,
	    "gcc-gpu-gpll0-vote"),
	S_DELAY(10u, "gcc-gpu-gpll0-delay"),

	/* GPUCC PLL configuration (gpu_cc_sm6115_probe); a running PLL is
	 * left untouched. */
	S_SKIP(CC, P0 + GTA4L_GPU_PLL_MODE, PLL_ON, PLL_ON, 5u,
	    "pll0-running"),
	S_W(CC, P0 + GTA4L_GPU_PLL_L_VAL, GTA4L_GPU_PLL0_L, "pll0-l"),
	S_W(CC, P0 + GTA4L_GPU_PLL_ALPHA_VAL, 0u, "pll0-alpha"),
	S_W(CC, P0 + GTA4L_GPU_PLL_CONFIG_CTL, GTA4L_GPU_PLL_CONFIG_CTL_VAL,
	    "pll0-config"),
	S_W(CC, P0 + GTA4L_GPU_PLL_ALPHA_VAL_U, GTA4L_GPU_PLL0_ALPHA_U,
	    "pll0-alpha-u"),
	S_RMW(CC, P0 + GTA4L_GPU_PLL_USER_CTL, PLL_USER_MASK, PLL0_USER_VAL,
	    "pll0-user"),
	S_SKIP(CC, P1 + GTA4L_GPU_PLL_MODE, PLL_ON, PLL_ON, 5u,
	    "pll1-running"),
	S_W(CC, P1 + GTA4L_GPU_PLL_L_VAL, GTA4L_GPU_PLL1_L, "pll1-l"),
	S_W(CC, P1 + GTA4L_GPU_PLL_ALPHA_VAL, GTA4L_GPU_PLL1_ALPHA,
	    "pll1-alpha"),
	S_W(CC, P1 + GTA4L_GPU_PLL_CONFIG_CTL, GTA4L_GPU_PLL_CONFIG_CTL_VAL,
	    "pll1-config"),
	S_W(CC, P1 + GTA4L_GPU_PLL_ALPHA_VAL_U, GTA4L_GPU_PLL1_ALPHA_U,
	    "pll1-alpha-u"),
	S_RMW(CC, P1 + GTA4L_GPU_PLL_USER_CTL, PLL_USER_MASK, PLL1_USER_VAL,
	    "pll1-user"),
	/* Recommended CBCR wakeup/sleep and GX memory retention. */
	S_RMW(CC, GTA4L_GPU_CC_CX_GMU_CBCR, 0xff0u, 0xff0u, "cx-gmu-wake"),
	S_RMW(CC, GTA4L_GPU_CC_GX_GFX3D_CBCR,
	    GTA4L_GPU_CBCR_FORCE_MEM_CORE_ON | GTA4L_GPU_CBCR_FORCE_MEM_PERIPH_ON,
	    GTA4L_GPU_CBCR_FORCE_MEM_CORE_ON | GTA4L_GPU_CBCR_FORCE_MEM_PERIPH_ON,
	    "gx-gfx3d-retain"),

	/* GPU_CX_GDSC (votable: status in GDS_HW_CTRL). */
	S_RMW(CC, GTA4L_GPU_CC_CX_GDSCR, GDSC_INIT_MASK, GDSC_INIT_VAL,
	    "cx-gdsc-init"),
	S_RMW(CC, GTA4L_GPU_CC_CX_GDSCR, GTA4L_GPU_GDSC_SW_COLLAPSE, 0u,
	    "cx-gdsc-enable"),
	S_DELAY(1u, "cx-gdsc-settle"),
	S_POLL(CC, GTA4L_GPU_CC_CX_GDS_HW_CTRL, GTA4L_GPU_GDSC_PWR_ON,
	    GTA4L_GPU_GDSC_PWR_ON, 2000u, "cx-gdsc-on"),

	/* GCC GPU NoC/BIMC branches report CLK_OFF until GPU_CX_GDSC is on
	 * (hardware run gpu1: snoc_dvm stayed 80000001 with CX collapsed),
	 * so they follow the CX power-up as in the Linux resume order. */
	S_RMW(GCC, GTA4L_GPU_GCC_GPU_MEMNOC_GFX_CBCR, CBCR_EN, CBCR_EN,
	    "gcc-gpu-memnoc-gfx"),
	S_DELAY(10u, "gcc-gpu-memnoc-gfx-delay"),
	S_RMW(GCC, GTA4L_GPU_GCC_GPU_SNOC_DVM_GFX_CBCR, CBCR_EN, CBCR_EN,
	    "gcc-gpu-snoc-dvm-gfx"),
	S_POLL(GCC, GTA4L_GPU_GCC_GPU_SNOC_DVM_GFX_CBCR, CLK_OFF, 0u, 200u,
	    "gcc-gpu-snoc-dvm-gfx-on"),
	S_RMW(GCC, GTA4L_GPU_GCC_BIMC_GPU_AXI_CBCR, CBCR_EN, CBCR_EN,
	    "gcc-bimc-gpu-axi"),
	S_DELAY(10u, "gcc-bimc-gpu-axi-delay"),

	/* CX clocks. */
	S_RMW(CC, GTA4L_GPU_CC_AHB_CBCR, CBCR_EN, CBCR_EN, "cc-ahb"),
	S_DELAY(10u, "cc-ahb-delay"),
	S_RMW(CC, GTA4L_GPU_CC_CXO_CBCR, CBCR_EN, CBCR_EN, "cc-cxo"),
	S_POLL(CC, GTA4L_GPU_CC_CXO_CBCR, CLK_OFF, 0u, 200u, "cc-cxo-on"),
	S_RMW(CC, GTA4L_GPU_CC_CXO_AON_CBCR, CBCR_EN, CBCR_EN, "cc-cxo-aon"),
	S_DELAY(10u, "cc-cxo-aon-delay"),
	S_RMW(CC, GTA4L_GPU_CC_SLEEP_CBCR, CBCR_EN, CBCR_EN, "cc-sleep"),
	S_DELAY(10u, "cc-sleep-delay"),
	S_W(CC, GTA4L_GPU_CC_GMU_CMD_RCGR + GTA4L_GPU_RCG_CFG,
	    GTA4L_GPU_G2_GMU_CFG, "gmu-rcg-cfg"),
	S_RMW(CC, GTA4L_GPU_CC_GMU_CMD_RCGR, GTA4L_GPU_RCG_CMD_UPDATE,
	    GTA4L_GPU_RCG_CMD_UPDATE, "gmu-rcg-update"),
	S_POLL(CC, GTA4L_GPU_CC_GMU_CMD_RCGR, GTA4L_GPU_RCG_CMD_UPDATE, 0u,
	    500u, "gmu-rcg-updated"),
	S_RMW(CC, GTA4L_GPU_CC_CX_GMU_CBCR, CBCR_EN, CBCR_EN, "cc-cx-gmu"),
	S_POLL(CC, GTA4L_GPU_CC_CX_GMU_CBCR, CLK_OFF, 0u, 200u,
	    "cc-cx-gmu-on"),
	S_RMW(CC, GTA4L_GPU_CC_CX_SNOC_DVM_CBCR, CBCR_EN, CBCR_EN,
	    "cc-cx-snoc-dvm"),
	S_DELAY(10u, "cc-cx-snoc-dvm-delay"),
	S_RMW(CC, GTA4L_GPU_CC_HLOS1_VOTE_SMMU_CBCR, CBCR_EN, CBCR_EN,
	    "cc-smmu-vote"),
	S_POLL(CC, GTA4L_GPU_CC_HLOS1_VOTE_SMMU_CBCR, CLK_OFF, 0u, 200u,
	    "cc-smmu-vote-on"),

	/* GPU_GX_GDSC: SW_RESET pulse, CLAMP_IO release, then power. */
	S_RMW(CC, GTA4L_GPU_CC_GX_GDSCR, GDSC_INIT_MASK, GDSC_INIT_VAL,
	    "gx-gdsc-init"),
	S_RMW(CC, GTA4L_GPU_CC_GX_BCR, 1u, 1u, "gx-bcr-assert"),
	S_DELAY(1u, "gx-bcr-hold"),
	S_RMW(CC, GTA4L_GPU_CC_GX_BCR, 1u, 0u, "gx-bcr-deassert"),
	S_RMW(CC, GTA4L_GPU_CC_GX_CLAMP_IO_CTRL, 1u, 0u, "gx-clamp-release"),
	S_RMW(CC, GTA4L_GPU_CC_GX_GDSCR, GTA4L_GPU_GDSC_SW_COLLAPSE, 0u,
	    "gx-gdsc-enable"),
	S_POLL(CC, GTA4L_GPU_CC_GX_GDSCR, GTA4L_GPU_GDSC_PWR_ON,
	    GTA4L_GPU_GDSC_PWR_ON, 2000u, "gx-gdsc-on"),
	S_DELAY(1u, "gx-gdsc-settle"),

	/* PLL1 (clk_alpha_pll_enable) and gfx3d at 320 MHz (PLL1 aux / 2). */
	S_SKIP(CC, P1 + GTA4L_GPU_PLL_MODE, PLL_ON, PLL_ON, 5u,
	    "pll1-enabled"),
	S_RMW(CC, P1 + GTA4L_GPU_PLL_MODE, GTA4L_GPU_PLL_MODE_BYPASSNL,
	    GTA4L_GPU_PLL_MODE_BYPASSNL, "pll1-bypassnl"),
	S_DELAY(5u, "pll1-bypass-delay"),
	S_RMW(CC, P1 + GTA4L_GPU_PLL_MODE, GTA4L_GPU_PLL_MODE_RESET_N,
	    GTA4L_GPU_PLL_MODE_RESET_N, "pll1-reset-n"),
	S_POLL(CC, P1 + GTA4L_GPU_PLL_MODE, GTA4L_GPU_PLL_MODE_LOCK_DET,
	    GTA4L_GPU_PLL_MODE_LOCK_DET, 1000u, "pll1-lock"),
	S_RMW(CC, P1 + GTA4L_GPU_PLL_MODE, GTA4L_GPU_PLL_MODE_OUTCTRL,
	    GTA4L_GPU_PLL_MODE_OUTCTRL, "pll1-outctrl"),
	S_W(CC, GTA4L_GPU_CC_GX_GFX3D_CMD_RCGR + GTA4L_GPU_RCG_CFG,
	    GTA4L_GPU_G2_GFX3D_CFG, "gfx3d-rcg-cfg"),
	S_RMW(CC, GTA4L_GPU_CC_GX_GFX3D_CMD_RCGR, GTA4L_GPU_RCG_CMD_UPDATE,
	    GTA4L_GPU_RCG_CMD_UPDATE, "gfx3d-rcg-update"),
	S_POLL(CC, GTA4L_GPU_CC_GX_GFX3D_CMD_RCGR, GTA4L_GPU_RCG_CMD_UPDATE,
	    0u, 500u, "gfx3d-rcg-updated"),
	S_RMW(CC, GTA4L_GPU_CC_GX_CXO_CBCR, CBCR_EN, CBCR_EN, "cc-gx-cxo"),
	S_DELAY(10u, "cc-gx-cxo-delay"),
	S_RMW(CC, GTA4L_GPU_CC_GX_GFX3D_CBCR, CBCR_EN, CBCR_EN,
	    "cc-gx-gfx3d"),
	S_DELAY(10u, "cc-gx-gfx3d-delay"),
	S_RMW(CC, GTA4L_GPU_CC_CX_GFX3D_CBCR, CBCR_EN, CBCR_EN,
	    "cc-cx-gfx3d"),
	S_DELAY(10u, "cc-cx-gfx3d-delay"),
};

const struct gta4l_gpu_step *
gta4l_gpu_power_program(size_t *count)
{
	if (count != NULL) {
		*count = sizeof(power_steps) / sizeof(power_steps[0]);
	}
	return power_steps;
}

/* ---- G3 static hw_init program ------------------------------------------ */
#define R(dword) GTA4L_GPU_KGSL_REG(dword)
#define G(dword) GTA4L_GPU_GMUW_OFFSET(dword)
#define NORDWR(reg, len) ((1u << 31) | (((uint32_t)(len) & 0x3fffu) << 18) | \
	((uint32_t)(reg) & 0x3ffffu))
#define RDONLY(reg, len) ((((uint32_t)(len) & 0x3fffu) << 18) | \
	((uint32_t)(reg) & 0x3ffffu))
#define PROT(i, v) S_W(KG, R(GTA4L_A6XX_CP_PROTECT(i)), (v), "cp-protect")
#define HWCG(reg, v) S_W(KG, R(reg), (v), "hwcg")
#define HWCG_COUNT 46u
#define TRAP_LO ((uint32_t)GTA4L_GPU_UCHE_TRAP_BASE)
#define TRAP_HI ((uint32_t)(GTA4L_GPU_UCHE_TRAP_BASE >> 32))
#define TRAP_MAX_LO ((uint32_t)(GTA4L_GPU_UCHE_TRAP_BASE + 0xfc0u))
#define TRAP_MAX_HI ((uint32_t)((GTA4L_GPU_UCHE_TRAP_BASE + 0xfc0u) >> 32))
/* UBWC 1.0, highest bank bit 14 (hbb_lo 1), 64-byte min access, all
 * three swizzle levels: a6xx_set_ubwc_config() for qcom,sm6115. */
#define UBWC_NC_MODE 0x0000000bu
#define UBWC_UCHE_MODE 0x00a00000u

static const struct gta4l_gpu_step hwinit_steps[] = {
	S_W(KG, R(GTA4L_A6XX_GBIF_HALT), 0u, "gbif-halt"),
	S_READ(KG, R(GTA4L_A6XX_GBIF_HALT), "gbif-halt-post"),
	S_W(KG, R(GTA4L_A6XX_RBBM_GBIF_HALT), 0u, "rbbm-gbif-halt"),
	S_READ(KG, R(GTA4L_A6XX_RBBM_GBIF_HALT), "rbbm-gbif-halt-post"),
	S_W(KG, R(GTA4L_A6XX_RBBM_SECVID_TSB_CNTL), 0u, "tsb-cntl"),
	S_W(KG, R(GTA4L_A6XX_RBBM_SECVID_TSB_TRUSTED_BASE), 0u, "tsb-base"),
	S_W(KG, R(GTA4L_A6XX_RBBM_SECVID_TSB_TRUSTED_BASE + 1u), 0u,
	    "tsb-base-hi"),
	S_W(KG, R(GTA4L_A6XX_RBBM_SECVID_TSB_TRUSTED_SIZE), 0u, "tsb-size"),
	S_W(KG, R(GTA4L_A6XX_CP_ADDR_MODE_CNTL), 1u, "addr-mode-cp"),
	S_W(KG, R(GTA4L_A6XX_VSC_ADDR_MODE_CNTL), 1u, "addr-mode-vsc"),
	S_W(KG, R(GTA4L_A6XX_GRAS_ADDR_MODE_CNTL), 1u, "addr-mode-gras"),
	S_W(KG, R(GTA4L_A6XX_RB_ADDR_MODE_CNTL), 1u, "addr-mode-rb"),
	S_W(KG, R(GTA4L_A6XX_PC_ADDR_MODE_CNTL), 1u, "addr-mode-pc"),
	S_W(KG, R(GTA4L_A6XX_HLSQ_ADDR_MODE_CNTL), 1u, "addr-mode-hlsq"),
	S_W(KG, R(GTA4L_A6XX_VFD_ADDR_MODE_CNTL), 1u, "addr-mode-vfd"),
	S_W(KG, R(GTA4L_A6XX_VPC_ADDR_MODE_CNTL), 1u, "addr-mode-vpc"),
	S_W(KG, R(GTA4L_A6XX_UCHE_ADDR_MODE_CNTL), 1u, "addr-mode-uche"),
	S_W(KG, R(GTA4L_A6XX_SP_ADDR_MODE_CNTL), 1u, "addr-mode-sp"),
	S_W(KG, R(GTA4L_A6XX_TPL1_ADDR_MODE_CNTL), 1u, "addr-mode-tpl1"),
	S_W(KG, R(GTA4L_A6XX_RBBM_SECVID_TSB_ADDR_MODE_CNTL), 1u,
	    "addr-mode-tsb"),
	/* a6xx_set_hwcg(true): GMU-wrapper CGC, a612_hwcg, RBBM_CLOCK_CNTL. */
	S_W(GW, G(GTA4L_A6XX_GMU_AO_GMU_CGC_MODE_CNTL), 0x00020202u,
	    "cgc-mode"),
	S_W(GW, G(GTA4L_A6XX_GMU_AO_GMU_CGC_DELAY_CNTL), 0x00010111u,
	    "cgc-delay"),
	S_W(GW, G(GTA4L_A6XX_GMU_AO_GMU_CGC_HYST_CNTL), 0x00005555u,
	    "cgc-hyst"),
	S_SKIP(KG, R(GTA4L_A6XX_RBBM_CLOCK_CNTL), 0xffffffffu,
	    GTA4L_A610_CLOCK_CNTL_ON, HWCG_COUNT + 1u, "hwcg-already"),
	HWCG(0x00b0u, 0x22222222u), HWCG(0x00b4u, 0x02222220u),
	HWCG(0x00b8u, 0x00000081u), HWCG(0x00bcu, 0x0000f3cfu),
	HWCG(0x00c0u, 0x22222222u), HWCG(0x00c4u, 0x22222222u),
	HWCG(0x00c8u, 0x22222222u), HWCG(0x00ccu, 0x00022222u),
	HWCG(0x00d0u, 0x11111111u), HWCG(0x00d4u, 0x11111111u),
	HWCG(0x00d8u, 0x11111111u), HWCG(0x00dcu, 0x00011111u),
	HWCG(0x00e0u, 0x77777777u), HWCG(0x00e4u, 0x77777777u),
	HWCG(0x00e8u, 0x77777777u), HWCG(0x00ecu, 0x00077777u),
	HWCG(0x00f0u, 0x22222222u), HWCG(0x00f4u, 0x01202222u),
	HWCG(0x00f8u, 0x00002220u), HWCG(0x0100u, 0x00040f00u),
	HWCG(0x0104u, 0x05522022u), HWCG(0x0105u, 0x00005555u),
	HWCG(0x0106u, 0x00000011u), HWCG(0x0107u, 0x00445044u),
	HWCG(0x0108u, 0x04222222u), HWCG(0x0111u, 0x00002222u),
	HWCG(0x0114u, 0x02222222u), HWCG(0x0117u, 0x00000002u),
	HWCG(0x011bu, 0x00002222u), HWCG(0x0109u, 0x00004000u),
	HWCG(0x0112u, 0x00002222u), HWCG(0x0115u, 0x00000200u),
	HWCG(0x011cu, 0x00000000u), HWCG(0x010au, 0x00000000u),
	HWCG(0x0113u, 0x00000000u), HWCG(0x0116u, 0x04104004u),
	HWCG(0x011du, 0x00000000u), HWCG(0x010bu, 0x22222222u),
	HWCG(0x0110u, 0x00000004u), HWCG(0x010fu, 0x00000002u),
	HWCG(0x0533u, 0x00000182u), HWCG(0x0044u, 0x00000000u),
	HWCG(0x0042u, 0x00000000u), HWCG(0x0118u, 0x00000222u),
	HWCG(0x0119u, 0x00000111u), HWCG(0x011au, 0x00000555u),
	S_W(KG, R(GTA4L_A6XX_RBBM_CLOCK_CNTL), GTA4L_A610_CLOCK_CNTL_ON,
	    "rbbm-clock-cntl"),
	/* GMU-wrapper GBIF CX configuration (a610 family). */
	S_W(KG, R(GTA4L_A6XX_GBIF_QSB_SIDE0), 0x00071620u, "gbif-side0"),
	S_W(KG, R(GTA4L_A6XX_GBIF_QSB_SIDE0 + 1u), 0x00071620u, "gbif-side1"),
	S_W(KG, R(GTA4L_A6XX_GBIF_QSB_SIDE0 + 2u), 0x00071620u, "gbif-side2"),
	S_W(KG, R(GTA4L_A6XX_GBIF_QSB_SIDE0 + 3u), 0x00071620u, "gbif-side3"),
	S_W(KG, R(GTA4L_A6XX_RBBM_GBIF_CLIENT_QOS_CNTL), 0x3u, "gbif-qos"),
	S_W(KG, R(GTA4L_A6XX_RBBM_PERFCTR_GPU_BUSY_MASKED), 0xffffffffu,
	    "busy-mask"),
	S_W(KG, R(GTA4L_A6XX_UCHE_WRITE_RANGE_MAX), TRAP_MAX_LO,
	    "uche-write-max"),
	S_W(KG, R(GTA4L_A6XX_UCHE_WRITE_RANGE_MAX + 1u), TRAP_MAX_HI,
	    "uche-write-max-hi"),
	S_W(KG, R(GTA4L_A6XX_UCHE_TRAP_BASE), TRAP_LO, "uche-trap"),
	S_W(KG, R(GTA4L_A6XX_UCHE_TRAP_BASE + 1u), TRAP_HI, "uche-trap-hi"),
	S_W(KG, R(GTA4L_A6XX_UCHE_WRITE_THRU_BASE), TRAP_LO, "uche-thru"),
	S_W(KG, R(GTA4L_A6XX_UCHE_WRITE_THRU_BASE + 1u), TRAP_HI,
	    "uche-thru-hi"),
	S_W(KG, R(GTA4L_A6XX_UCHE_GMEM_RANGE_MIN), GTA4L_GPU_GMEM_VA,
	    "gmem-min"),
	S_W(KG, R(GTA4L_A6XX_UCHE_GMEM_RANGE_MIN + 1u), 0u, "gmem-min-hi"),
	S_W(KG, R(GTA4L_A6XX_UCHE_GMEM_RANGE_MAX),
	    GTA4L_GPU_GMEM_VA + GTA4L_GPU_GMEM_BYTES - 1u, "gmem-max"),
	S_W(KG, R(GTA4L_A6XX_UCHE_GMEM_RANGE_MAX + 1u), 0u, "gmem-max-hi"),
	S_W(KG, R(GTA4L_A6XX_UCHE_FILTER_CNTL), 0x804u, "uche-filter"),
	S_W(KG, R(GTA4L_A6XX_UCHE_CACHE_WAYS), 0x4u, "uche-ways"),
	S_W(KG, R(GTA4L_A6XX_CP_ROQ_THRESHOLDS_2), 0x00800060u, "roq-2"),
	S_W(KG, R(GTA4L_A6XX_CP_ROQ_THRESHOLDS_1), 0x40201b16u, "roq-1"),
	S_W(KG, R(GTA4L_A6XX_CP_MEM_POOL_SIZE), 48u, "mem-pool-size"),
	S_W(KG, R(GTA4L_A6XX_CP_MEM_POOL_DBG_ADDR), 47u, "mem-pool-dbg"),
	S_W(KG, R(GTA4L_A6XX_PC_DBG_ECO_CNTL), 0x00080000u, "prim-fifo"),
	S_W(KG, R(GTA4L_A6XX_CP_AHB_CNTL), 0x1u, "cp-ahb-cntl"),
	S_W(KG, R(GTA4L_A6XX_RBBM_PERFCTR_CNTL), 0x1u, "perfctr-cntl"),
	S_W(KG, R(GTA4L_A6XX_CP_PERFCTR_CP_SEL(0)), 0u, "cp-perf-sel0"),
	S_W(KG, R(GTA4L_A6XX_RB_NC_MODE_CNTL), UBWC_NC_MODE, "ubwc-rb"),
	S_W(KG, R(GTA4L_A6XX_TPL1_NC_MODE_CNTL), UBWC_NC_MODE, "ubwc-tpl1"),
	S_W(KG, R(GTA4L_A6XX_SP_NC_MODE_CNTL), UBWC_NC_MODE, "ubwc-sp"),
	S_W(KG, R(GTA4L_A6XX_UCHE_MODE_CNTL), UBWC_UCHE_MODE, "ubwc-uche"),
	S_W(KG, R(GTA4L_A6XX_RBBM_NC_MODE_CNTL), 0u, "ubwc-rbbm"),
	S_W(KG, R(GTA4L_A6XX_RBBM_INTERFACE_HANG_INT_CNTL),
	    (1u << 30) | 0x3ffffu, "hang-detect"),
	S_W(KG, R(GTA4L_A6XX_UCHE_CLIENT_PF), (1u << 7) | 1u, "uche-client-pf"),
	S_W(GW, G(GTA4L_A6XX_GMU_AO_GPU_CX_BUSY_MASK), 0xff000000u,
	    "cx-busy-mask"),
	S_RMW(GW, G(GTA4L_A6XX_GMU_CX_GMU_POWER_COUNTER_SELECT_0), 0xffu,
	    1u << 5, "power-counter-select"),
	S_W(GW, G(GTA4L_A6XX_GMU_CX_GMU_POWER_COUNTER_ENABLE), 1u,
	    "power-counter-enable"),
	/* a6xx_set_cp_protect() with a630_protect. */
	S_W(KG, R(GTA4L_A6XX_CP_PROTECT_CNTL), 0xbu, "cp-protect-cntl"),
	PROT(0, RDONLY(0x00000, 0x04ff)), PROT(1, RDONLY(0x00501, 0x0005)),
	PROT(2, RDONLY(0x0050b, 0x02f4)), PROT(3, NORDWR(0x0050e, 0x0000)),
	PROT(4, NORDWR(0x00510, 0x0000)), PROT(5, NORDWR(0x00534, 0x0000)),
	PROT(6, NORDWR(0x00800, 0x0082)), PROT(7, NORDWR(0x008a0, 0x0008)),
	PROT(8, NORDWR(0x008ab, 0x0024)), PROT(9, RDONLY(0x008de, 0x00ae)),
	PROT(10, NORDWR(0x00900, 0x004d)), PROT(11, NORDWR(0x0098d, 0x0272)),
	PROT(12, NORDWR(0x00e00, 0x0001)), PROT(13, NORDWR(0x00e03, 0x000c)),
	PROT(14, NORDWR(0x03c00, 0x00c3)), PROT(15, RDONLY(0x03cc4, 0x1fff)),
	PROT(16, NORDWR(0x08630, 0x01cf)), PROT(17, NORDWR(0x08e00, 0x0000)),
	PROT(18, NORDWR(0x08e08, 0x0000)), PROT(19, NORDWR(0x08e50, 0x001f)),
	PROT(20, NORDWR(0x09624, 0x01db)), PROT(21, NORDWR(0x09e70, 0x0001)),
	PROT(22, NORDWR(0x09e78, 0x0187)), PROT(23, NORDWR(0x0a630, 0x01cf)),
	PROT(24, NORDWR(0x0ae02, 0x0000)), PROT(25, NORDWR(0x0ae50, 0x032f)),
	PROT(26, NORDWR(0x0b604, 0x0000)), PROT(27, NORDWR(0x0be02, 0x0001)),
	PROT(28, NORDWR(0x0be20, 0x17df)), PROT(29, NORDWR(0x0f000, 0x0bff)),
	PROT(30, RDONLY(0x0fc00, 0x1fff)), PROT(31, NORDWR(0x11c00, 0x0000)),
	S_W(KG, R(GTA4L_A6XX_RBBM_INT_0_MASK), GTA4L_A610_INT_MASK,
	    "int-mask"),
};

const struct gta4l_gpu_step *
gta4l_gpu_hwinit_program(size_t *count)
{
	if (count != NULL) {
		*count = sizeof(hwinit_steps) / sizeof(hwinit_steps[0]);
	}
	return hwinit_steps;
}

/* ---- PM4 ------------------------------------------------------------------ */
uint32_t
gta4l_pm4_odd_parity(uint32_t value)
{
	value ^= value >> 16;
	value ^= value >> 8;
	value ^= value >> 4;
	value &= 0xfu;
	return (~0x6996u >> value) & 1u;
}

uint32_t
gta4l_pm4_type4(uint32_t reg, uint32_t count)
{
	return GTA4L_PM4_TYPE4 | (count & 0x7fu) |
	    (gta4l_pm4_odd_parity(count) << 7) | ((reg & 0x3ffffu) << 8) |
	    (gta4l_pm4_odd_parity(reg) << 27);
}

uint32_t
gta4l_pm4_type7(uint32_t opcode, uint32_t count)
{
	return GTA4L_PM4_TYPE7 | (count & 0x3fffu) |
	    (gta4l_pm4_odd_parity(count) << 15) | ((opcode & 0x7fu) << 16) |
	    (gta4l_pm4_odd_parity(opcode) << 23);
}

void
gta4l_gpu_ring_init(struct gta4l_gpu_ring *ring, uint32_t *words,
    uint32_t capacity)
{
	if (ring == NULL) {
		return;
	}
	ring->words = words;
	ring->capacity = words != NULL ? capacity : 0u;
	ring->wptr = 0u;
	ring->overflow = 0u;
}

int
gta4l_gpu_ring_emit(struct gta4l_gpu_ring *ring, const uint32_t *words,
    uint32_t count)
{
	uint32_t i;

	if (ring == NULL || ring->words == NULL || words == NULL ||
	    ring->overflow != 0u || count > ring->capacity ||
	    ring->wptr > ring->capacity - count) {
		if (ring != NULL) {
			ring->overflow = 1u;
		}
		return GTA4L_GPU_INVALID;
	}
	for (i = 0u; i < count; i++) {
		ring->words[ring->wptr + i] = words[i];
	}
	ring->wptr += count;
	return GTA4L_GPU_OK;
}

int
gta4l_gpu_ring_reserve(struct gta4l_gpu_ring *ring, uint32_t count)
{
	uint32_t left;

	if (ring == NULL || ring->words == NULL || ring->overflow != 0u ||
	    count == 0u || count >= ring->capacity || ring->wptr > ring->capacity) {
		return GTA4L_GPU_INVALID;
	}
	left = ring->capacity - ring->wptr;
	if (left >= count) {
		return 0;
	}
	if (left != 0u) {
		uint32_t i;

		/* One NOP whose payload runs to the last dword of the ring. */
		ring->words[ring->wptr] = gta4l_pm4_type7(GTA4L_CP_NOP, left - 1u);
		for (i = 1u; i < left; i++) {
			ring->words[ring->wptr + i] = 0u;
		}
	}
	ring->wptr = 0u;
	return 1;
}

int
gta4l_gpu_emit_indirect(struct gta4l_gpu_ring *ring, uint64_t iova,
    uint32_t dwords)
{
	const uint32_t words[4] = {
		gta4l_pm4_type7(GTA4L_CP_INDIRECT_BUFFER, 3u), (uint32_t)iova,
		(uint32_t)(iova >> 32), dwords & 0xfffffu
	};

	if (dwords == 0u || dwords > 0xfffffu || (iova & 3u) != 0u) {
		return GTA4L_GPU_INVALID;
	}
	return gta4l_gpu_ring_emit(ring, words, 4u);
}

/* a6xx_cp_init(): CP_ME_INIT with multiple contexts and error detection. */
int
gta4l_gpu_emit_me_init(struct gta4l_gpu_ring *ring)
{
	const uint32_t words[9] = {
		gta4l_pm4_type7(GTA4L_CP_ME_INIT, 8u),
		0x0000002fu, 0x00000003u, 0x20000000u, 0u, 0u, 0u, 0u, 0u
	};

	return gta4l_gpu_ring_emit(ring, words, 9u);
}

int
gta4l_gpu_emit_secure_mode(struct gta4l_gpu_ring *ring, uint32_t on)
{
	const uint32_t words[2] = {
		gta4l_pm4_type7(GTA4L_CP_SET_SECURE_MODE, 1u), on != 0u ? 1u : 0u
	};

	return gta4l_gpu_ring_emit(ring, words, 2u);
}

int
gta4l_gpu_emit_where_am_i(struct gta4l_gpu_ring *ring, uint64_t shadow)
{
	const uint32_t words[3] = {
		gta4l_pm4_type7(GTA4L_CP_WHERE_AM_I, 2u), (uint32_t)shadow,
		(uint32_t)(shadow >> 32)
	};

	return gta4l_gpu_ring_emit(ring, words, 3u);
}

int
gta4l_gpu_emit_mem_write(struct gta4l_gpu_ring *ring, uint64_t iova,
    uint32_t value)
{
	const uint32_t words[4] = {
		gta4l_pm4_type7(GTA4L_CP_MEM_WRITE, 3u), (uint32_t)iova,
		(uint32_t)(iova >> 32), value
	};

	return gta4l_gpu_ring_emit(ring, words, 4u);
}

/* CACHE_FLUSH_TS without the IRQ bit: G3 polls the fence; no GPU IRQ
 * handler is registered. */
int
gta4l_gpu_emit_fence(struct gta4l_gpu_ring *ring, uint64_t iova,
    uint32_t seqno)
{
	const uint32_t words[5] = {
		gta4l_pm4_type7(GTA4L_CP_EVENT_WRITE, 4u), GTA4L_CACHE_FLUSH_TS,
		(uint32_t)iova, (uint32_t)(iova >> 32), seqno
	};

	return gta4l_gpu_ring_emit(ring, words, 5u);
}

int
gta4l_gpu_emit_reg_to_mem(struct gta4l_gpu_ring *ring, uint32_t reg,
    uint64_t iova)
{
	const uint32_t words[4] = {
		gta4l_pm4_type7(GTA4L_CP_REG_TO_MEM, 3u),
		(reg & 0x3ffffu) | (1u << 18), (uint32_t)iova,
		(uint32_t)(iova >> 32)
	};

	return gta4l_gpu_ring_emit(ring, words, 4u);
}

/* ---- A6xx 2D engine --------------------------------------------------------- */
int
gta4l_gpu_emit_reg_writes(struct gta4l_gpu_ring *ring, uint32_t reg,
    const uint32_t *values, uint32_t count)
{
	uint32_t words[17];
	uint32_t i;

	if (values == NULL || count == 0u || count > 16u) {
		return GTA4L_GPU_INVALID;
	}
	words[0] = gta4l_pm4_type4(reg, count);
	for (i = 0u; i < count; i++) {
		words[1u + i] = values[i];
	}
	return gta4l_gpu_ring_emit(ring, words, count + 1u);
}

/* fd6_event_write() on A6XX: *_TS events carry a timestamp write. */
int
gta4l_gpu_emit_event(struct gta4l_gpu_ring *ring, uint32_t event,
    uint64_t ts_iova)
{
	int ts = event == GTA4L_PC_CCU_FLUSH_COLOR_TS ||
	    event == GTA4L_PC_CCU_FLUSH_DEPTH_TS ||
	    event == GTA4L_CACHE_FLUSH_TS;
	uint32_t words[5];

	if (!ts) {
		words[0] = gta4l_pm4_type7(GTA4L_CP_EVENT_WRITE, 1u);
		words[1] = event & 0xffu;
		return gta4l_gpu_ring_emit(ring, words, 2u);
	}
	words[0] = gta4l_pm4_type7(GTA4L_CP_EVENT_WRITE, 4u);
	words[1] = event & 0xffu;
	words[2] = (uint32_t)ts_iova;
	words[3] = (uint32_t)(ts_iova >> 32);
	words[4] = 0u;
	return gta4l_gpu_ring_emit(ring, words, 5u);
}

static int
emit_wfi(struct gta4l_gpu_ring *ring)
{
	const uint32_t w = gta4l_pm4_type7(GTA4L_CP_WAIT_FOR_IDLE, 0u);

	return gta4l_gpu_ring_emit(ring, &w, 1u);
}

static int
emit_reg(struct gta4l_gpu_ring *ring, uint32_t reg, uint32_t value)
{
	return gta4l_gpu_emit_reg_writes(ring, reg, &value, 1u);
}

int
gta4l_gpu_emit_2d_init(struct gta4l_gpu_ring *ring)
{
	/* A610 raw_magic_regs, then the non-context RB magic behind a WFI. */
	static const struct {
		uint32_t reg;
		uint32_t value;
	} magic[] = {
		{ 0x9804u, 0xfu },		/* PC_MODE_CNTL */
		{ 0x9805u, 0u },		/* PC_POWER_CNTL */
		{ 0xa0f8u, 0u },		/* VFD_POWER_CNTL */
		{ 0xb600u, 0u },		/* TPL1_DBG_ECO_CNTL */
		{ 0x8600u, 0u },		/* GRAS_DBG_ECO_CNTL */
		{ 0xae03u, 0u },		/* SP_CHICKEN_BITS */
		{ 0xae00u, 0u },		/* SP_DBG_ECO_CNTL */
		{ 0xbe04u, 0u },		/* HLSQ_DBG_ECO_CNTL */
		{ 0x9600u, 0u },		/* VPC_DBG_ECO_CNTL */
		{ 0x0e12u, 0x10000000u },	/* UCHE_UNKNOWN_0E12 */
	};
	size_t i;
	int status = emit_wfi(ring);

	for (i = 0u; status == GTA4L_GPU_OK &&
	    i < sizeof(magic) / sizeof(magic[0]); i++) {
		status = emit_reg(ring, magic[i].reg, magic[i].value);
	}
	if (status == GTA4L_GPU_OK) {
		status = emit_reg(ring, GTA4L_A6XX_RB_DBG_ECO_CNTL,
		    GTA4L_A610_RB_DBG_ECO_CNTL);
	}
	if (status == GTA4L_GPU_OK) {
		status = emit_reg(ring, GTA4L_A6XX_RB_RBP_CNTL,
		    GTA4L_A610_RB_RBP_CNTL);
	}
	return status;
}

int
gta4l_gpu_emit_2d_fill(struct gta4l_gpu_ring *ring, uint64_t dst_iova,
    uint32_t pitch, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
    uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint64_t ts_iova)
{
	const uint32_t marker[2] = {
		gta4l_pm4_type7(GTA4L_CP_SET_MARKER, 1u), GTA4L_RM6_BLIT2DSCALE
	};
	const uint32_t blit[2] = {
		gta4l_pm4_type7(GTA4L_CP_BLIT, 1u), GTA4L_BLIT_OP_SCALE
	};
	uint32_t coords[2];
	uint32_t color[4];
	uint32_t dst[4];
	uint32_t flag[3] = { 0u, 0u, 0u };
	int st;

	if (ring == NULL || (dst_iova & 63u) != 0u || pitch == 0u ||
	    (pitch & 63u) != 0u || (pitch >> 6) > 0xffffu || w == 0u ||
	    h == 0u || x + w > 0x4000u || y + h > 0x4000u ||
	    (uint64_t)(x + w) * 4u > pitch) {
		return GTA4L_GPU_INVALID;
	}
	coords[0] = (x & 0x3fffu) | ((y & 0x3fffu) << 16);
	coords[1] = ((x + w - 1u) & 0x3fffu) | (((y + h - 1u) & 0x3fffu) << 16);
	color[0] = r;
	color[1] = g;
	color[2] = b;
	color[3] = a;
	dst[0] = GTA4L_A610_A2D_DEST_INFO_BGRA8;
	dst[1] = (uint32_t)dst_iova;
	dst[2] = (uint32_t)(dst_iova >> 32);
	dst[3] = pitch >> 6;
	/* emit_setup(): clean + invalidate CCU, 2D marker, sysmem CCU. */
	st = gta4l_gpu_emit_event(ring, GTA4L_PC_CCU_FLUSH_COLOR_TS, ts_iova);
	if (st == GTA4L_GPU_OK) {
		st = gta4l_gpu_emit_event(ring, GTA4L_PC_CCU_FLUSH_DEPTH_TS,
		    ts_iova);
	}
	if (st == GTA4L_GPU_OK) {
		st = gta4l_gpu_emit_event(ring, GTA4L_PC_CCU_INVALIDATE_COLOR, 0u);
	}
	if (st == GTA4L_GPU_OK) {
		st = gta4l_gpu_emit_event(ring, GTA4L_PC_CCU_INVALIDATE_DEPTH, 0u);
	}
	if (st == GTA4L_GPU_OK) {
		st = gta4l_gpu_ring_emit(ring, marker, 2u);
	}
	if (st == GTA4L_GPU_OK) {
		st = emit_wfi(ring);
	}
	if (st == GTA4L_GPU_OK) {
		st = emit_reg(ring, GTA4L_A6XX_RB_CCU_CNTL,
		    GTA4L_A610_RB_CCU_CNTL_SYSMEM);
	}
	/* clear_surface_setup(): coordinates, color, blit setup. */
	if (st == GTA4L_GPU_OK) {
		st = gta4l_gpu_emit_reg_writes(ring, GTA4L_A6XX_GRAS_A2D_DEST_TL,
		    coords, 2u);
	}
	if (st == GTA4L_GPU_OK) {
		st = gta4l_gpu_emit_reg_writes(ring,
		    GTA4L_A6XX_RB_A2D_CLEAR_COLOR_DW0, color, 4u);
	}
	if (st == GTA4L_GPU_OK) {
		st = emit_reg(ring, GTA4L_A6XX_RB_A2D_BLT_CNTL,
		    GTA4L_A610_A2D_BLT_CNTL_FILL);
	}
	if (st == GTA4L_GPU_OK) {
		st = emit_reg(ring, GTA4L_A6XX_GRAS_A2D_BLT_CNTL,
		    GTA4L_A610_A2D_BLT_CNTL_FILL);
	}
	if (st == GTA4L_GPU_OK) {
		st = emit_reg(ring, GTA4L_A6XX_SP_A2D_OUTPUT_INFO,
		    GTA4L_A610_A2D_OUTPUT_INFO);
	}
	if (st == GTA4L_GPU_OK) {
		st = emit_reg(ring, GTA4L_A6XX_RB_A2D_PIXEL_CNTL, 0u);
	}
	/* emit_blit_dst(): linear BGRA8 destination, no UBWC flags. */
	if (st == GTA4L_GPU_OK) {
		st = gta4l_gpu_emit_reg_writes(ring,
		    GTA4L_A6XX_RB_A2D_DEST_BUFFER_INFO, dst, 4u);
	}
	if (st == GTA4L_GPU_OK) {
		st = gta4l_gpu_emit_reg_writes(ring,
		    GTA4L_A6XX_RB_A2D_DEST_FLAG_BUFFER_BASE, flag, 3u);
	}
	/* emit_blit_fini() and the CCU flush CP_BLIT needs. */
	if (st == GTA4L_GPU_OK) {
		st = gta4l_gpu_ring_emit(ring, blit, 2u);
	}
	if (st == GTA4L_GPU_OK) {
		st = emit_wfi(ring);
	}
	if (st == GTA4L_GPU_OK) {
		st = gta4l_gpu_emit_event(ring, GTA4L_PC_CCU_FLUSH_COLOR_TS,
		    ts_iova);
	}
	if (st == GTA4L_GPU_OK) {
		st = emit_wfi(ring);
	}
	return st;
}

/* ---- adreno_smmu ---------------------------------------------------------- */
static int
smr_valid(uint32_t smr, uint32_t s2cr, uint32_t exids)
{
	return exids != 0u ? (s2cr & GTA4L_GPU_SMMU_S2CR_EXIDVALID) != 0u :
	    (smr & GTA4L_GPU_SMMU_SMR_VALID) != 0u;
}

int
gta4l_gpu_smmu_choose(const struct gta4l_gpu_smmu_id *id,
    const uint32_t *smr, const uint32_t *s2cr,
    struct gta4l_gpu_smmu_choice *choice)
{
	uint32_t i;
	int free_index = -1;

	if (choice == NULL) {
		return GTA4L_GPU_INVALID;
	}
	choice->smr_index = -1;
	choice->cb = -1;
	choice->reused_smr = 0u;
	choice->cb_busy = 0u;
	if (id == NULL || smr == NULL || s2cr == NULL ||
	    id->layout_valid == 0u || id->nsmrg == 0u ||
	    id->nsmrg > GTA4L_GPU_SMMU_MAX_SMR || id->numcb == 0u) {
		return GTA4L_GPU_INVALID;
	}
	for (i = 0u; i < id->nsmrg; i++) {
		int valid = smr_valid(smr[i], s2cr[i], id->exids);

		if (valid && choice->smr_index < 0 &&
		    (gta4l_gpu_smmu_smr_matches(smr[i], s2cr[i], id->exids,
		    GTA4L_GPU_SMMU_SID) ||
		    gta4l_gpu_smmu_smr_matches(smr[i], s2cr[i], id->exids,
		    GTA4L_GPU_SMMU_SID | GTA4L_GPU_SMMU_SID_MASK))) {
			choice->smr_index = (int)i;
			choice->reused_smr = 1u;
		}
		if (!valid && free_index < 0) {
			free_index = (int)i;
		}
	}
	if (choice->smr_index < 0) {
		choice->smr_index = free_index;
	}
	for (i = 0u; i < id->nsmrg; i++) {
		struct gta4l_gpu_smmu_s2cr decoded;

		if ((int)i == choice->smr_index ||
		    !smr_valid(smr[i], s2cr[i], id->exids)) {
			continue;
		}
		gta4l_gpu_smmu_s2cr_decode(s2cr[i], &decoded);
		if (decoded.type == 0u && decoded.cbndx == 0u) {
			choice->cb_busy = 1u;
		}
	}
	if (choice->cb_busy == 0u) {
		choice->cb = 0;
	}
	return (choice->smr_index >= 0 && choice->cb == 0) ?
	    GTA4L_GPU_OK : GTA4L_GPU_INVALID;
}

static uint64_t *
smmu_leaf(struct gta4l_wifi_smmu_tables *tables, uint32_t iova)
{
	uint32_t rel = iova - GTA4L_WIFI_SMMU_IOVA_BASE;
	uint32_t page = rel / 0x00200000u;

	if (page >= GTA4L_WIFI_SMMU_L3_PAGES) {
		return NULL;
	}
	return &tables->l3[page][(iova >> 12) & 0x1ffu];
}

/* Every leaf of the range is checked before any is changed, so a refused
 * range leaves the tables untouched. */
static int
smmu_leaf_update(struct gta4l_wifi_smmu_tables *tables, uint32_t iova,
    uint32_t bytes, uint64_t clear, uint64_t set)
{
	uint32_t offset;
	int changed = 0;

	if (tables == NULL || bytes == 0u || (bytes & 0xfffu) != 0u ||
	    (iova & 0xfffu) != 0u || iova < GTA4L_WIFI_SMMU_IOVA_BASE ||
	    (uint64_t)iova + bytes > (uint64_t)GTA4L_WIFI_SMMU_IOVA_BASE +
	    GTA4L_WIFI_SMMU_DMA_MAX_BYTES) {
		return -1;
	}
	for (offset = 0u; offset < bytes; offset += 0x1000u) {
		uint64_t *pte = smmu_leaf(tables, iova + offset);

		if (pte == NULL || (*pte & GTA4L_WIFI_SMMU_PTE_VALID) == 0u) {
			return -1;
		}
	}
	for (offset = 0u; offset < bytes; offset += 0x1000u) {
		uint64_t *pte = smmu_leaf(tables, iova + offset);
		uint64_t next = (*pte & ~clear) | set;

		if (next != *pte) {
			*pte = next;
			changed++;
		}
	}
	return changed;
}

int
gta4l_gpu_smmu_unmap(struct gta4l_wifi_smmu_tables *tables, uint32_t iova,
    uint32_t bytes)
{
	return smmu_leaf_update(tables, iova, bytes, ~0ull, 0u);
}

int
gta4l_gpu_smmu_set_readonly(struct gta4l_wifi_smmu_tables *tables,
    uint32_t iova, uint32_t bytes)
{
	return smmu_leaf_update(tables, iova, bytes, 0u,
	    GTA4L_GPU_SMMU_PTE_AP_RDONLY);
}

int
gta4l_gpu_smmu_allow_exec(struct gta4l_wifi_smmu_tables *tables,
    uint32_t iova, uint32_t bytes)
{
	return smmu_leaf_update(tables, iova, bytes,
	    GTA4L_WIFI_SMMU_PTE_PXN | GTA4L_WIFI_SMMU_PTE_UXN, 0u);
}

uint64_t
gta4l_gpu_fat_mount_bytes(const uint8_t boot[512], uint64_t partition_bytes)
{
	uint32_t bytes_per_sector;
	uint64_t total;

	if (boot == NULL) {
		return partition_bytes;
	}
	bytes_per_sector = (uint32_t)boot[11] | ((uint32_t)boot[12] << 8);
	total = (uint32_t)boot[19] | ((uint32_t)boot[20] << 8);
	if (total == 0u) {
		total = (uint32_t)boot[32] | ((uint32_t)boot[33] << 8) |
		    ((uint32_t)boot[34] << 16) | ((uint32_t)boot[35] << 24);
	}
	if (bytes_per_sector != 512u || total == 0u) {
		return partition_bytes;
	}
	total *= 512u;
	return total > partition_bytes ? total : partition_bytes;
}

void
gta4l_gpu_scm_smmu_aperture(uint32_t context_bank,
    struct gta4l_wifi_scm_call *call)
{
	if (call == NULL) {
		return;
	}
	memset(call, 0, sizeof(*call));
	call->function = gta4l_gpu_scm_function(GTA4L_GPU_SCM_OWNER_SIP,
	    GTA4L_GPU_SCM_SVC_MP, GTA4L_GPU_SCM_MP_CP_SMMU_APERTURE, 0);
	call->arginfo = 4u;
	call->args[0] = 0xffff0000u | (context_bank & 0xffu);
	call->args[1] = 0xffffffffu;
	call->args[2] = 0xffffffffu;
	call->args[3] = 0xffffffffu;
}

/* ---- Firmware ------------------------------------------------------------- */
/* SM-T505N stock pins (docs/gpu-audit.md section 9.1): a630_sqe.fw from
 * super/vendor /firmware, a610_zap from apnhlos /image. */
const struct gta4l_wifi_firmware_pin gta4l_gpu_firmware_pins[] = {
	{ "a630_sqe.fw", 32264u, {
	    0x57, 0xee, 0xce, 0x0d, 0x80, 0x32, 0xb0, 0xab,
	    0x24, 0x67, 0xd8, 0x56, 0xc3, 0x04, 0xce, 0x22,
	    0xf5, 0x02, 0xae, 0x8d, 0x4b, 0x2f, 0x81, 0x69,
	    0xb9, 0xd1, 0xca, 0x89, 0x0c, 0xeb, 0x46, 0x3c } },
	{ "a610_zap.mdt", 6860u, {
	    0xf7, 0x67, 0x4f, 0x76, 0x35, 0x97, 0xb0, 0xd8,
	    0xa9, 0x46, 0xa2, 0xca, 0x35, 0x64, 0x13, 0x54,
	    0x05, 0x83, 0x4b, 0xcb, 0x66, 0x39, 0xa8, 0x95,
	    0xd9, 0x25, 0x08, 0x24, 0xd4, 0x31, 0x6e, 0x0e } },
	{ "a610_zap.b02", 2096u, {
	    0x84, 0xc6, 0x57, 0x99, 0x6f, 0x3e, 0xc6, 0x0a,
	    0x90, 0xd0, 0xc7, 0x22, 0x3f, 0xaa, 0xd9, 0xb0,
	    0x70, 0x00, 0x74, 0xfe, 0x00, 0xdc, 0x55, 0x59,
	    0x6e, 0x0d, 0x3b, 0xa6, 0x9b, 0x91, 0x4d, 0x33 } },
};
const size_t gta4l_gpu_firmware_pin_count =
    sizeof(gta4l_gpu_firmware_pins) / sizeof(gta4l_gpu_firmware_pins[0]);

const struct gta4l_wifi_firmware_pin *
gta4l_gpu_firmware_pin_find(const char *name)
{
	size_t i;

	if (name == NULL) {
		return NULL;
	}
	for (i = 0u; i < gta4l_gpu_firmware_pin_count; i++) {
		if (strcmp(gta4l_gpu_firmware_pins[i].name, name) == 0) {
			return &gta4l_gpu_firmware_pins[i];
		}
	}
	return NULL;
}

static uint32_t
le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int
gta4l_gpu_sqe_check(const uint8_t *file, size_t bytes, uint32_t *version,
    uint32_t *whereami)
{
	uint32_t first;
	uint32_t ok;

	if (version != NULL) {
		*version = 0u;
	}
	if (whereami != NULL) {
		*whereami = 0u;
	}
	if (file == NULL || bytes < 16u || bytes > GTA4L_GPU_SQE_MAX_BYTES ||
	    (bytes & 3u) != 0u) {
		return GTA4L_GPU_INVALID;
	}
	first = le32(file + 4u);
	if (version != NULL) {
		*version = first & 0xfffu;
	}
	ok = (((first & 0xfu) == 0xau) && ((le32(file + 12u) & 0xfu) >= 1u)) ||
	    ((first & 0xfffu) >= 0x190u);
	if (whereami != NULL) {
		*whereami = ok;
	}
	return ok != 0u ? GTA4L_GPU_OK : GTA4L_GPU_INVALID;
}

int
gta4l_gpu_zap_segment_path(uint32_t index, char *path, size_t size)
{
	static const char prefix[] = "image/a610_zap.b";
	size_t n = sizeof(prefix) - 1u;

	if (path == NULL || index > 99u || size < n + 3u) {
		return GTA4L_GPU_INVALID;
	}
	memcpy(path, prefix, n);
	path[n] = (char)('0' + index / 10u);
	path[n + 1u] = (char)('0' + index % 10u);
	path[n + 2u] = '\0';
	return GTA4L_GPU_OK;
}
