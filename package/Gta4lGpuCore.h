/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Portable gta4l Adreno 610 (SM6115) GPU G1 core.
 *
 * Pure decoders and access rules for the read-only G1 probe
 * (docs/gpu-audit.md section 6). No MMIO, allocation or kernel API is
 * used here, so every rule is host-tested under ASan/UBSan by
 * scripts/test-gta4l-gpu.py.
 *
 * Register offsets and values come from the pinned limonabisi/linux-gta4l
 * hardware contract (gta4l-7.2-clean 65019bff: sm6115.dtsi,
 * sm6115-samsung-gta4l.dts, gcc-sm6115.c, gpucc-sm6115.c, a6xx_catalog.c)
 * and are recorded in docs/gpu-audit.md section 3. No Linux code is
 * imported.
 */
#ifndef GTA4L_GPU_CORE_H
#define GTA4L_GPU_CORE_H

#include <stddef.h>
#include <stdint.h>

#define GTA4L_GPU_OK 0
#define GTA4L_GPU_INVALID (-1)
#define GTA4L_GPU_UNKNOWN (-2)

/* ---- Identity ---------------------------------------------------------- */
#define GTA4L_GPU_CHIP_ID 0x06010000u
#define GTA4L_GPU_PAS_ID 13u
#define GTA4L_GPU_IRQ_SPI 177u
#define GTA4L_GPU_SMMU_GLOBAL_SPI 163u
#define GTA4L_GPU_SMMU_CB_SPI_FIRST 167u
#define GTA4L_GPU_SMMU_CB_SPI_COUNT 8u
#define GTA4L_GPU_GMEM_BYTES 0x00021000u
#define GTA4L_GPU_GMEM_VA 0x00100000u
#define GTA4L_GPU_VA_LIMIT 0x100000000ull
#define GTA4L_GPU_XO_HZ 19200000u
#define GTA4L_GPU_GPLL0_HZ 600000000u

/* gta4l board override of the mainline pil_gpu_mem (0x56115000). */
#define GTA4L_GPU_ZAP_BASE 0x55615000u
#define GTA4L_GPU_ZAP_SIZE 0x00002000u
#define GTA4L_GPU_ZAP_MAINLINE_BASE 0x56115000u

/* ---- MMIO windows ------------------------------------------------------ */
#define GTA4L_GPU_KGSL_BASE 0x05900000u
#define GTA4L_GPU_KGSL_SIZE 0x00040000u
#define GTA4L_GPU_CX_DBGC_BASE 0x05961000u
#define GTA4L_GPU_CX_DBGC_SIZE 0x00000800u
#define GTA4L_GPU_GMU_WRAPPER_BASE 0x0596a000u
#define GTA4L_GPU_GMU_WRAPPER_SIZE 0x00030000u
#define GTA4L_GPU_GPUCC_BASE 0x05990000u
#define GTA4L_GPU_GPUCC_SIZE 0x00009000u
#define GTA4L_GPU_CX_MISC_BASE 0x0599e000u
#define GTA4L_GPU_CX_MISC_SIZE 0x00001000u
#define GTA4L_GPU_SMMU_BASE 0x059a0000u
#define GTA4L_GPU_SMMU_SIZE 0x00010000u
#define GTA4L_GPU_GCC_BASE 0x01400000u
#define GTA4L_GPU_GCC_SIZE 0x001f0000u
#define GTA4L_GPU_QFPROM_BASE 0x01b40000u
#define GTA4L_GPU_QFPROM_SIZE 0x00007000u
#define GTA4L_GPU_PAGE 0x1000u

/* ---- GCC GPU branches (offsets from GTA4L_GPU_GCC_BASE) ----------------- */
#define GTA4L_GPU_GCC_GPU_CFG_AHB_CBCR 0x36004u
#define GTA4L_GPU_GCC_GPU_MEMNOC_GFX_CBCR 0x3600cu
#define GTA4L_GPU_GCC_GPU_SNOC_DVM_GFX_CBCR 0x36018u
#define GTA4L_GPU_GCC_QMIP_GPU_CFG_AHB_CBCR 0x36040u
#define GTA4L_GPU_GCC_GPU_THROTTLE_CORE_CBCR 0x36048u
#define GTA4L_GPU_GCC_GPU_IREF_CBCR 0x36100u
#define GTA4L_GPU_GCC_BIMC_GPU_AXI_CBCR 0x71154u
#define GTA4L_GPU_GCC_APCS_CLOCK_BRANCH_ENA 0x79004u
#define GTA4L_GPU_GCC_APCS_CLOCK_BRANCH_ENA_2 0x7900cu
#define GTA4L_GPU_GCC_ENA_GPU_GPLL0 (1u << 15)
#define GTA4L_GPU_GCC_ENA_GPU_GPLL0_DIV (1u << 16)
#define GTA4L_GPU_GCC_ENA_GPU_THROTTLE_CORE (1u << 31)
#define GTA4L_GPU_GCC_ENA2_QMIP_GPU_CFG_AHB (1u << 4)

/* ---- GPUCC (offsets from GTA4L_GPU_GPUCC_BASE) -------------------------- */
#define GTA4L_GPU_CC_PLL0 0x0000u
#define GTA4L_GPU_CC_PLL1 0x0100u
#define GTA4L_GPU_PLL_MODE 0x00u
#define GTA4L_GPU_PLL_L_VAL 0x04u
#define GTA4L_GPU_PLL_ALPHA_VAL 0x08u
#define GTA4L_GPU_PLL_ALPHA_VAL_U 0x0cu
#define GTA4L_GPU_PLL_USER_CTL 0x10u
#define GTA4L_GPU_PLL_USER_CTL_U 0x14u
#define GTA4L_GPU_PLL_CONFIG_CTL 0x18u
#define GTA4L_GPU_PLL_TEST_CTL 0x1cu
#define GTA4L_GPU_PLL_TEST_CTL_U 0x20u
#define GTA4L_GPU_PLL_STATUS 0x24u
#define GTA4L_GPU_PLL_MODE_OUTCTRL (1u << 0)
#define GTA4L_GPU_PLL_MODE_BYPASSNL (1u << 1)
#define GTA4L_GPU_PLL_MODE_RESET_N (1u << 2)
#define GTA4L_GPU_PLL_MODE_VOTE_FSM_ENA (1u << 20)
#define GTA4L_GPU_PLL_MODE_ACTIVE (1u << 30)
#define GTA4L_GPU_PLL_MODE_LOCK_DET (1u << 31)
#define GTA4L_GPU_PLL_USER_ALPHA_EN (1u << 24)
#define GTA4L_GPU_PLL0_L 0x3eu
#define GTA4L_GPU_PLL0_ALPHA_U 0x80u
/* 1490 MHz VCO for the 745 MHz diagnostic OPP. Linux clk-alpha-pll
 * rounds the fraction up at 32 bits, then shifts left by eight. */
#define GTA4L_GPU_PLL0_TEST_L 77u
#define GTA4L_GPU_PLL0_TEST_ALPHA 0xaaaaab00u
#define GTA4L_GPU_PLL0_TEST_ALPHA_U 0x9au
#define GTA4L_GPU_PLL1_L 0x21u
#define GTA4L_GPU_PLL1_ALPHA 0x55555555u
#define GTA4L_GPU_PLL1_ALPHA_U 0x55u
#define GTA4L_GPU_PLL_CONFIG_CTL_VAL 0x4001055bu

#define GTA4L_GPU_CC_GX_BCR 0x1008u
#define GTA4L_GPU_CC_GX_GDSCR 0x100cu
#define GTA4L_GPU_CC_GX_GFX3D_CMD_RCGR 0x101cu
#define GTA4L_GPU_CC_CXO_AON_CBCR 0x1004u
#define GTA4L_GPU_CC_GX_GFX3D_CBCR 0x1054u
#define GTA4L_GPU_CC_GX_CXO_CBCR 0x1060u
#define GTA4L_GPU_CC_CX_GDSCR 0x106cu
#define GTA4L_GPU_CC_AHB_CBCR 0x1078u
#define GTA4L_GPU_CC_CRC_AHB_CBCR 0x107cu
#define GTA4L_GPU_CC_CX_SNOC_DVM_CBCR 0x108cu
#define GTA4L_GPU_CC_SLEEP_CBCR 0x1090u
#define GTA4L_GPU_CC_CX_GMU_CBCR 0x1098u
#define GTA4L_GPU_CC_CXO_CBCR 0x109cu
#define GTA4L_GPU_CC_CX_GFX3D_CBCR 0x10a4u
#define GTA4L_GPU_CC_GMU_CMD_RCGR 0x1120u
#define GTA4L_GPU_CC_GX_CLAMP_IO_CTRL 0x1508u
#define GTA4L_GPU_CC_CX_GDS_HW_CTRL 0x1540u
#define GTA4L_GPU_CC_HLOS1_VOTE_SMMU_CBCR 0x5000u

/* Branch (CBCR), RCG and GDSC bits. */
#define GTA4L_GPU_CBCR_ENABLE (1u << 0)
#define GTA4L_GPU_CBCR_HWCG (1u << 1)
#define GTA4L_GPU_CBCR_FORCE_MEM_PERIPH_ON (1u << 13)
#define GTA4L_GPU_CBCR_FORCE_MEM_CORE_ON (1u << 14)
#define GTA4L_GPU_CBCR_CLK_OFF (1u << 31)
#define GTA4L_GPU_RCG_CMD_UPDATE (1u << 0)
#define GTA4L_GPU_RCG_CMD_ROOT_EN (1u << 1)
#define GTA4L_GPU_RCG_CMD_ROOT_OFF (1u << 31)
#define GTA4L_GPU_RCG_CFG 0x4u
#define GTA4L_GPU_GDSC_SW_COLLAPSE (1u << 0)
#define GTA4L_GPU_GDSC_HW_CONTROL (1u << 1)
#define GTA4L_GPU_GDSC_PWR_ON (1u << 31)

/* ---- QFPROM speed bin (gpu-speed-bin@6006, bits <5 8>) ----------------- */
#define GTA4L_GPU_QFPROM_SPEED_WORD 0x6004u
#define GTA4L_GPU_QFPROM_SPEED_BYTE 0x6006u
#define GTA4L_GPU_SPEED_BIN_UNKNOWN 0xffu
#define GTA4L_GPU_OPP_COUNT 8u

/* ---- Adreno 610 core registers (byte offsets from KGSL base) ------------ */
#define GTA4L_GPU_REG_RBBM_INT_0_STATUS (0x0201u * 4u)
#define GTA4L_GPU_REG_RBBM_STATUS (0x0210u * 4u)
#define GTA4L_GPU_REG_CP_HW_FAULT (0x0821u * 4u)
#define GTA4L_GPU_REG_CP_SQE_INSTR_BASE (0x0830u * 4u)

/* ---- adreno_smmu (qcom,sm6115-smmu-500, Arm SMMUv2) -------------------- */
#define GTA4L_GPU_SMMU_SID 0x0000u
#define GTA4L_GPU_SMMU_SID_MASK 0x0001u
#define GTA4L_GPU_SMMU_REG_SCR0 0x000u
#define GTA4L_GPU_SMMU_REG_ID0 0x020u
#define GTA4L_GPU_SMMU_REG_ID1 0x024u
#define GTA4L_GPU_SMMU_REG_ID2 0x028u
#define GTA4L_GPU_SMMU_REG_ID7 0x03cu
#define GTA4L_GPU_SMMU_REG_GFSR 0x048u
#define GTA4L_GPU_SMMU_REG_GFSYNR0 0x050u
#define GTA4L_GPU_SMMU_REG_SMR(n) (0x800u + 4u * (uint32_t)(n))
#define GTA4L_GPU_SMMU_REG_S2CR(n) (0xc00u + 4u * (uint32_t)(n))
#define GTA4L_GPU_SMMU_GR1_CBAR(n) (4u * (uint32_t)(n))
#define GTA4L_GPU_SMMU_GR1_CBA2R(n) (0x800u + 4u * (uint32_t)(n))
#define GTA4L_GPU_SMMU_CB_SCTLR 0x00u
#define GTA4L_GPU_SMMU_CB_TCR2 0x10u
#define GTA4L_GPU_SMMU_CB_TTBR0 0x20u
#define GTA4L_GPU_SMMU_CB_TTBR1 0x28u
#define GTA4L_GPU_SMMU_CB_TCR 0x30u
#define GTA4L_GPU_SMMU_CB_CONTEXTIDR 0x34u
#define GTA4L_GPU_SMMU_CB_MAIR0 0x38u
#define GTA4L_GPU_SMMU_CB_FSR 0x58u
#define GTA4L_GPU_SMMU_CB_FAR 0x60u
#define GTA4L_GPU_SMMU_CB_FSYNR0 0x68u
#define GTA4L_GPU_SMMU_SMR_VALID (1u << 31)
#define GTA4L_GPU_SMMU_S2CR_EXIDVALID (1u << 10)
#define GTA4L_GPU_SMMU_SCTLR_M (1u << 0)
#define GTA4L_GPU_SMMU_MAX_SMR 128u
#define GTA4L_GPU_SMMU_MAX_CB 128u

/* ---- Qualcomm SCM (ARM64 SiP owner) ------------------------------------ */
#define GTA4L_GPU_SCM_OWNER_SIP 2u
#define GTA4L_GPU_SCM_SMC64 (1ull << 30)
#define GTA4L_GPU_SCM_FAST_CALL (1ull << 31)
#define GTA4L_GPU_SCM_SVC_INFO 0x06u
#define GTA4L_GPU_SCM_SVC_PIL 0x02u
#define GTA4L_GPU_SCM_INFO_IS_CALL_AVAIL 0x01u
#define GTA4L_GPU_SCM_PAS_IS_SUPPORTED 0x07u
#define GTA4L_GPU_SCM_INTERRUPTED 1
#define GTA4L_GPU_SCM_BUSY (-12)

/* ---- Decoded state ------------------------------------------------------ */
struct gta4l_gpu_branch {
	uint8_t enabled;	/* software enable bit */
	uint8_t running;	/* CLK_OFF clear */
	uint8_t hwcg;
	uint8_t force_core;
	uint8_t force_periph;
};

struct gta4l_gpu_gdsc {
	uint8_t on;		/* PWR_ON in the status register */
	uint8_t sw_collapse;
	uint8_t hw_control;
};

struct gta4l_gpu_pll {
	uint8_t locked;
	uint8_t active;
	uint8_t outctrl;
	uint8_t reset_n;
	uint8_t bypass_off;	/* BYPASSNL set: PLL output, not XO bypass */
	uint8_t vote_fsm;
	uint8_t alpha_en;
	uint8_t running;	/* locked, out of reset and output enabled */
	uint32_t l;
	uint64_t alpha40;
	uint64_t rate_hz;	/* VCO rate from L/alpha; 0 if L is 0 */
};

struct gta4l_gpu_rcg {
	uint8_t root_on;	/* ROOT_OFF clear */
	uint8_t root_en;
	uint8_t update_pending;
	uint8_t src;
	uint8_t div_raw;	/* half-integer divider field */
	uint64_t parent_hz;	/* 0 if the source is not modelled */
	uint64_t rate_hz;	/* 0 if the parent is unknown */
};

/* Register snapshot used by the access gate. gpucc_valid stays 0 when the
 * GPUCC window was not read (its AHB interface clock was off). */
struct gta4l_gpu_power {
	uint32_t gcc_cfg_ahb;
	uint32_t gcc_memnoc_gfx;
	uint32_t gcc_snoc_dvm_gfx;
	uint32_t gcc_bimc_gpu_axi;
	uint32_t gpucc_valid;
	uint32_t cx_gdscr;
	uint32_t cx_gds_hw_ctrl;
	uint32_t gx_gdscr;
	uint32_t cc_ahb;
	uint32_t cc_smmu_vote;
	uint32_t cc_gx_gfx3d;
	uint32_t cc_cx_gfx3d;
	uint32_t cc_cx_gmu;
	uint32_t cc_cxo;
};

/* Missing-requirement bits returned by the access gates; 0 means allowed. */
#define GTA4L_GPU_NEED_GCC_CFG_AHB (1u << 0)
#define GTA4L_GPU_NEED_GPUCC_READ (1u << 1)
#define GTA4L_GPU_NEED_CX_GDSC (1u << 2)
#define GTA4L_GPU_NEED_CC_AHB (1u << 3)
#define GTA4L_GPU_NEED_CC_SMMU_VOTE (1u << 4)
#define GTA4L_GPU_NEED_GCC_MEMNOC (1u << 5)
#define GTA4L_GPU_NEED_GCC_SNOC_DVM (1u << 6)
#define GTA4L_GPU_NEED_GX_GDSC (1u << 7)
#define GTA4L_GPU_NEED_CC_GX_GFX3D (1u << 8)
#define GTA4L_GPU_NEED_GCC_BIMC_AXI (1u << 9)
#define GTA4L_GPU_NEED_CC_CX_GMU (1u << 10)
#define GTA4L_GPU_NEED_CC_CXO (1u << 11)

struct gta4l_gpu_opp {
	uint32_t hz;
	uint16_t rpm_level;	/* RPM_SMD_LEVEL_* VDDCX corner */
	uint8_t supported_hw;	/* opp-supported-hw mask */
	uint8_t source;		/* gfx3d RCG source: 2 PLL0 aux2, 3 PLL1 aux */
	const char *corner;
};

struct gta4l_gpu_speed {
	uint32_t fuse;		/* 8-bit fuse value */
	uint32_t bin;		/* speed bin, or GTA4L_GPU_SPEED_BIN_UNKNOWN */
	uint32_t supported_hw;	/* BIT(bin); BIT(0) for unknown fuses */
	uint32_t known;
	uint32_t max_hz;	/* highest OPP allowed by supported_hw */
	uint32_t opp_count;
};

struct gta4l_gpu_smmu_id {
	uint32_t nsmrg;
	uint32_t numcb;
	uint32_t nums2cb;
	uint32_t numirpt;
	uint32_t pgshift;
	uint32_t numpage;
	uint32_t ias_bits;
	uint32_t oas_bits;
	uint32_t ubs_bits;
	uint8_t s1ts;
	uint8_t s2ts;
	uint8_t nts;
	uint8_t sms;
	uint8_t exids;
	uint8_t ptfs_4k;
	uint8_t layout_valid;	/* global + CB space fit the mapped window */
	uint8_t va_fits;	/* stage-1 input covers the 4 GiB GPU VA */
	uint32_t gr1_offset;
	uint32_t cb_offset;
};

struct gta4l_gpu_smmu_s2cr {
	uint8_t type;		/* 0 translate, 1 bypass, 2 fault */
	uint8_t cbndx;
};

struct gta4l_gpu_scm_call {
	uint64_t function;
	uint64_t arginfo;
	uint64_t args[4];
};

/* ---- Decoders ------------------------------------------------------------ */
void gta4l_gpu_branch_decode(uint32_t cbcr, struct gta4l_gpu_branch *out);
void gta4l_gpu_gdsc_decode(uint32_t gdscr, uint32_t status,
    struct gta4l_gpu_gdsc *out);
void gta4l_gpu_pll_decode(uint32_t mode, uint32_t l, uint32_t alpha,
    uint32_t alpha_u, uint32_t user_ctl, struct gta4l_gpu_pll *out);
uint64_t gta4l_gpu_pll_rate(uint32_t l, uint64_t alpha40, int alpha_en);
void gta4l_gpu_gfx3d_rcg_decode(uint32_t cmd, uint32_t cfg,
    uint64_t pll0_aux2_hz, uint64_t pll1_aux_hz, struct gta4l_gpu_rcg *out);
void gta4l_gpu_gmu_rcg_decode(uint32_t cmd, uint32_t cfg,
    uint64_t pll0_hz, uint64_t pll1_hz, struct gta4l_gpu_rcg *out);

/* ---- Access gates ------------------------------------------------------- */
uint32_t gta4l_gpu_gpucc_gate(uint32_t gcc_cfg_ahb);
uint32_t gta4l_gpu_smmu_gate(const struct gta4l_gpu_power *power);
uint32_t gta4l_gpu_core_gate(const struct gta4l_gpu_power *power);

/* ---- Speed bin and OPP table ------------------------------------------- */
const struct gta4l_gpu_opp *gta4l_gpu_opp_table(size_t *count);
uint32_t gta4l_gpu_speed_fuse(uint32_t qfprom_word_6004);
void gta4l_gpu_speed_decode(uint32_t fuse, struct gta4l_gpu_speed *out);
extern uint32_t gta4l_gpu_probe_supported_hw;
int gta4l_gpu_clock_allowed(uint32_t mhz, uint32_t hw, uint32_t cx, int32_t temp_dc, uint32_t limit_dc);
int gta4l_gpu_test_745_allowed(uint32_t hw, uint32_t cx, int32_t temp_dc, uint32_t limit_dc);

/* ---- SMMU ---------------------------------------------------------------- */
uint32_t gta4l_gpu_smmu_size_bits(uint32_t field);
int gta4l_gpu_smmu_decode(uint32_t id0, uint32_t id1, uint32_t id2,
    uint32_t window_bytes, struct gta4l_gpu_smmu_id *out);
uint32_t gta4l_gpu_smmu_cb_base(const struct gta4l_gpu_smmu_id *id,
    uint32_t cb);
int gta4l_gpu_smmu_smr_matches(uint32_t smr, uint32_t s2cr, int exids,
    uint32_t sid);
void gta4l_gpu_smmu_s2cr_decode(uint32_t s2cr,
    struct gta4l_gpu_smmu_s2cr *out);

/* ---- Read-only SCM queries --------------------------------------------- */
uint64_t gta4l_gpu_scm_function(uint32_t owner, uint32_t service,
    uint32_t command, int fast);
void gta4l_gpu_scm_is_call_available(uint32_t service, uint32_t command,
    struct gta4l_gpu_scm_call *call);
void gta4l_gpu_scm_pas_supported(uint32_t pas_id,
    struct gta4l_gpu_scm_call *call);
int gta4l_gpu_scm_result_supported(int64_t status, uint64_t result);

/* ---- Boot argument ------------------------------------------------------ */
#define GTA4L_GPU_MODE_OFF 0u
#define GTA4L_GPU_MODE_G1 1u
#define GTA4L_GPU_MODE_G2 2u
#define GTA4L_GPU_MODE_G3 3u
#define GTA4L_GPU_MODE_G3B 4u
#define GTA4L_GPU_MODE_G4 5u
#define GTA4L_GPU_MODE_NATIVE 6u	/* G2, then NativeAdreno (NativeMetal's driver) */
int gta4l_gpu_mode_supported(uint32_t mode);

#endif /* GTA4L_GPU_CORE_H */
