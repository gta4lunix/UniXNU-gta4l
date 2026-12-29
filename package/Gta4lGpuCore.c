// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * Portable gta4l Adreno 610 (SM6115) GPU G1 core: register decoders,
 * read-access gates, speed-bin/OPP table and SMMU ID decoding. See
 * Gta4lGpuCore.h and docs/gpu-audit.md.
 */
#include "Gta4lGpuCore.h"

#include <string.h>

/* ---- Decoders ------------------------------------------------------------ */
void
gta4l_gpu_branch_decode(uint32_t cbcr, struct gta4l_gpu_branch *out)
{
	if (out == NULL) {
		return;
	}
	out->enabled = (cbcr & GTA4L_GPU_CBCR_ENABLE) != 0u;
	out->running = (cbcr & GTA4L_GPU_CBCR_CLK_OFF) == 0u;
	out->hwcg = (cbcr & GTA4L_GPU_CBCR_HWCG) != 0u;
	out->force_core = (cbcr & GTA4L_GPU_CBCR_FORCE_MEM_CORE_ON) != 0u;
	out->force_periph = (cbcr & GTA4L_GPU_CBCR_FORCE_MEM_PERIPH_ON) != 0u;
}

/* status is the register PWR_ON is polled from: GDS_HW_CTRL for the
 * votable CX GDSC, the GDSCR itself for GX. */
void
gta4l_gpu_gdsc_decode(uint32_t gdscr, uint32_t status,
    struct gta4l_gpu_gdsc *out)
{
	if (out == NULL) {
		return;
	}
	out->on = (status & GTA4L_GPU_GDSC_PWR_ON) != 0u;
	out->sw_collapse = (gdscr & GTA4L_GPU_GDSC_SW_COLLAPSE) != 0u;
	out->hw_control = (gdscr & GTA4L_GPU_GDSC_HW_CONTROL) != 0u;
}

/* Default-type alpha PLL: 40-bit alpha (ALPHA_VAL plus the low byte of
 * ALPHA_VAL_U), truncated to 32 bits before scaling. */
uint64_t
gta4l_gpu_pll_rate(uint32_t l, uint64_t alpha40, int alpha_en)
{
	uint64_t rate = (uint64_t)GTA4L_GPU_XO_HZ * l;

	if (alpha_en != 0) {
		uint64_t a = (alpha40 & 0xffffffffffull) >> 8;

		rate += ((uint64_t)GTA4L_GPU_XO_HZ * a) >> 32;
	}
	return rate;
}

void
gta4l_gpu_pll_decode(uint32_t mode, uint32_t l, uint32_t alpha,
    uint32_t alpha_u, uint32_t user_ctl, struct gta4l_gpu_pll *out)
{
	if (out == NULL) {
		return;
	}
	memset(out, 0, sizeof(*out));
	out->locked = (mode & GTA4L_GPU_PLL_MODE_LOCK_DET) != 0u;
	out->active = (mode & GTA4L_GPU_PLL_MODE_ACTIVE) != 0u;
	out->outctrl = (mode & GTA4L_GPU_PLL_MODE_OUTCTRL) != 0u;
	out->reset_n = (mode & GTA4L_GPU_PLL_MODE_RESET_N) != 0u;
	out->bypass_off = (mode & GTA4L_GPU_PLL_MODE_BYPASSNL) != 0u;
	out->vote_fsm = (mode & GTA4L_GPU_PLL_MODE_VOTE_FSM_ENA) != 0u;
	out->alpha_en = (user_ctl & GTA4L_GPU_PLL_USER_ALPHA_EN) != 0u;
	out->running = out->locked && (out->outctrl || out->active);
	out->l = l & 0xffffu;
	out->alpha40 = ((uint64_t)(alpha_u & 0xffu) << 32) | alpha;
	out->rate_hz = out->l == 0u ? 0u :
	    gta4l_gpu_pll_rate(out->l, out->alpha40, out->alpha_en);
}

static void
rcg_decode(uint32_t cmd, uint32_t cfg, uint64_t parent_hz,
    struct gta4l_gpu_rcg *out)
{
	out->root_on = (cmd & GTA4L_GPU_RCG_CMD_ROOT_OFF) == 0u;
	out->root_en = (cmd & GTA4L_GPU_RCG_CMD_ROOT_EN) != 0u;
	out->update_pending = (cmd & GTA4L_GPU_RCG_CMD_UPDATE) != 0u;
	out->src = (uint8_t)((cfg >> 8) & 0x7u);
	out->div_raw = (uint8_t)(cfg & 0x1fu);
	out->parent_hz = parent_hz;
	out->rate_hz = parent_hz;
	if (parent_hz != 0u && out->div_raw != 0u) {
		out->rate_hz = parent_hz * 2u / ((uint64_t)out->div_raw + 1u);
	}
}

/* gpu_cc_gx_gfx3d_clk_src parent map 1: 0 XO, 2 PLL0 aux2, 3 PLL1 aux,
 * 5 GPLL0. Both PLL post-dividers are fixed at 1. */
void
gta4l_gpu_gfx3d_rcg_decode(uint32_t cmd, uint32_t cfg,
    uint64_t pll0_aux2_hz, uint64_t pll1_aux_hz, struct gta4l_gpu_rcg *out)
{
	uint64_t parent = 0u;

	if (out == NULL) {
		return;
	}
	memset(out, 0, sizeof(*out));
	switch ((cfg >> 8) & 0x7u) {
	case 0u:
		parent = GTA4L_GPU_XO_HZ;
		break;
	case 2u:
		parent = pll0_aux2_hz;
		break;
	case 3u:
		parent = pll1_aux_hz;
		break;
	case 5u:
		parent = GTA4L_GPU_GPLL0_HZ;
		break;
	default:
		break;
	}
	rcg_decode(cmd, cfg, parent, out);
}

/* gpu_cc_gmu_clk_src parent map 0: 0 XO, 1 PLL0, 3 PLL1, 5 GPLL0,
 * 6 GPLL0 div 2. */
void
gta4l_gpu_gmu_rcg_decode(uint32_t cmd, uint32_t cfg, uint64_t pll0_hz,
    uint64_t pll1_hz, struct gta4l_gpu_rcg *out)
{
	uint64_t parent = 0u;

	if (out == NULL) {
		return;
	}
	memset(out, 0, sizeof(*out));
	switch ((cfg >> 8) & 0x7u) {
	case 0u:
		parent = GTA4L_GPU_XO_HZ;
		break;
	case 1u:
		parent = pll0_hz;
		break;
	case 3u:
		parent = pll1_hz;
		break;
	case 5u:
		parent = GTA4L_GPU_GPLL0_HZ;
		break;
	case 6u:
		parent = GTA4L_GPU_GPLL0_HZ / 2u;
		break;
	default:
		break;
	}
	rcg_decode(cmd, cfg, parent, out);
}

/* ---- Access gates ------------------------------------------------------- */
static int
clk_running(uint32_t cbcr)
{
	return (cbcr & GTA4L_GPU_CBCR_CLK_OFF) == 0u;
}

/* GPUCC sits behind gcc_gpu_cfg_ahb_clk; a read with it gated can hang
 * the bus, so the window is only read while the branch reports running. */
uint32_t
gta4l_gpu_gpucc_gate(uint32_t gcc_cfg_ahb)
{
	return clk_running(gcc_cfg_ahb) ? 0u : GTA4L_GPU_NEED_GCC_CFG_AHB;
}

/* adreno_smmu: GPU_CX_GDSC plus the mem, hlos and iface clocks of the
 * sm6115.dtsi node and the GPUCC AHB interface. */
uint32_t
gta4l_gpu_smmu_gate(const struct gta4l_gpu_power *power)
{
	uint32_t missing = 0u;

	if (power == NULL) {
		return ~0u;
	}
	missing |= gta4l_gpu_gpucc_gate(power->gcc_cfg_ahb);
	if (power->gpucc_valid == 0u) {
		return missing | GTA4L_GPU_NEED_GPUCC_READ;
	}
	if ((power->cx_gds_hw_ctrl & GTA4L_GPU_GDSC_PWR_ON) == 0u) {
		missing |= GTA4L_GPU_NEED_CX_GDSC;
	}
	if (!clk_running(power->cc_ahb)) {
		missing |= GTA4L_GPU_NEED_CC_AHB;
	}
	if (!clk_running(power->cc_smmu_vote)) {
		missing |= GTA4L_GPU_NEED_CC_SMMU_VOTE;
	}
	if (!clk_running(power->gcc_memnoc_gfx)) {
		missing |= GTA4L_GPU_NEED_GCC_MEMNOC;
	}
	if (!clk_running(power->gcc_snoc_dvm_gfx)) {
		missing |= GTA4L_GPU_NEED_GCC_SNOC_DVM;
	}
	return missing;
}

/* Adreno core registers: both GDSCs and the gpu node's core, iface,
 * mem_iface, alt_mem_iface, gmu and xo clocks. */
uint32_t
gta4l_gpu_core_gate(const struct gta4l_gpu_power *power)
{
	uint32_t missing = 0u;

	if (power == NULL) {
		return ~0u;
	}
	missing |= gta4l_gpu_gpucc_gate(power->gcc_cfg_ahb);
	if (power->gpucc_valid == 0u) {
		return missing | GTA4L_GPU_NEED_GPUCC_READ;
	}
	if ((power->cx_gds_hw_ctrl & GTA4L_GPU_GDSC_PWR_ON) == 0u) {
		missing |= GTA4L_GPU_NEED_CX_GDSC;
	}
	if ((power->gx_gdscr & GTA4L_GPU_GDSC_PWR_ON) == 0u) {
		missing |= GTA4L_GPU_NEED_GX_GDSC;
	}
	if (!clk_running(power->cc_ahb)) {
		missing |= GTA4L_GPU_NEED_CC_AHB;
	}
	if (!clk_running(power->cc_gx_gfx3d)) {
		missing |= GTA4L_GPU_NEED_CC_GX_GFX3D;
	}
	if (!clk_running(power->gcc_bimc_gpu_axi)) {
		missing |= GTA4L_GPU_NEED_GCC_BIMC_AXI;
	}
	if (!clk_running(power->gcc_memnoc_gfx)) {
		missing |= GTA4L_GPU_NEED_GCC_MEMNOC;
	}
	if (!clk_running(power->cc_cx_gmu)) {
		missing |= GTA4L_GPU_NEED_CC_CX_GMU;
	}
	if (!clk_running(power->cc_cxo)) {
		missing |= GTA4L_GPU_NEED_CC_CXO;
	}
	return missing;
}

/* ---- Speed bin and OPP table ------------------------------------------- */
/* sm6115.dtsi gpu_opp_table; levels are RPM_SMD_LEVEL_* (TURBO_NO_CPR for
 * turbo_plus). */
static const struct gta4l_gpu_opp gpu_opps[GTA4L_GPU_OPP_COUNT] = {
	{ 320000000u, 64u, 0x1fu, 3u, "low_svs" },
	{ 465000000u, 128u, 0x1fu, 3u, "svs" },
	{ 600000000u, 192u, 0x1fu, 2u, "svs_plus" },
	{ 745000000u, 256u, 0x0fu, 2u, "nom" },
	{ 820000000u, 320u, 0x07u, 2u, "nom_plus" },
	{ 900000000u, 384u, 0x07u, 2u, "turbo" },
	{ 950000000u, 416u, 0x04u, 2u, "turbo_plus" },
	{ 980000000u, 416u, 0x03u, 2u, "turbo_plus" },
};

/* a6xx_catalog.c Bengal speed bins: fuse value -> bin. */
static const struct {
	uint8_t fuse;
	uint8_t bin;
} speed_bins[] = {
	{ 0u, 0u }, { 206u, 1u }, { 200u, 2u }, { 157u, 3u }, { 127u, 4u },
};

const struct gta4l_gpu_opp *
gta4l_gpu_opp_table(size_t *count)
{
	if (count != NULL) {
		*count = GTA4L_GPU_OPP_COUNT;
	}
	return gpu_opps;
}

/* The 16-bit cell at 0x6006 is the upper half of the word at 0x6004. */
uint32_t
gta4l_gpu_speed_fuse(uint32_t qfprom_word_6004)
{
	return ((qfprom_word_6004 >> 16) >> 5) & 0xffu;
}

void
gta4l_gpu_speed_decode(uint32_t fuse, struct gta4l_gpu_speed *out)
{
	size_t i;

	if (out == NULL) {
		return;
	}
	memset(out, 0, sizeof(*out));
	out->fuse = fuse;
	out->bin = GTA4L_GPU_SPEED_BIN_UNKNOWN;
	/* An unknown fuse falls back to BIT(0), as the Linux driver does. */
	out->supported_hw = 1u;
	for (i = 0u; i < sizeof(speed_bins) / sizeof(speed_bins[0]); i++) {
		if (speed_bins[i].fuse == fuse) {
			out->bin = speed_bins[i].bin;
			out->supported_hw = 1u << speed_bins[i].bin;
			out->known = 1u;
			break;
		}
	}
	for (i = 0u; i < GTA4L_GPU_OPP_COUNT; i++) {
		if ((gpu_opps[i].supported_hw & out->supported_hw) != 0u) {
			out->opp_count++;
			if (gpu_opps[i].hz > out->max_hz) {
				out->max_hz = gpu_opps[i].hz;
			}
		}
	}
}

int
gta4l_gpu_clock_allowed(uint32_t mhz, uint32_t hw, uint32_t cx,
    int32_t temp_dc, uint32_t limit_dc)
{
	const struct gta4l_gpu_opp *opp = NULL;
	size_t i;

	for (i = 0u; i < GTA4L_GPU_OPP_COUNT; i++) {
		if ((uint64_t)mhz * 1000000ull == gpu_opps[i].hz) {
			opp = &gpu_opps[i];
			break;
		}
	}
	if (opp == NULL || opp->source != 2u) {
		return 0;
	}
	return (hw & opp->supported_hw) != 0u && (hw & (hw - 1u)) == 0u &&
	    cx >= opp->rpm_level && temp_dc >= 0 && limit_dc >= 500u &&
	    limit_dc <= 700u && (uint32_t)temp_dc < limit_dc;
}

int
gta4l_gpu_test_745_allowed(uint32_t hw, uint32_t cx, int32_t temp_dc, uint32_t limit_dc)
{
	return gta4l_gpu_clock_allowed(745u, hw, cx, temp_dc, limit_dc);
}

/* ---- SMMU ---------------------------------------------------------------- */
uint32_t
gta4l_gpu_smmu_size_bits(uint32_t field)
{
	switch (field & 0xfu) {
	case 0u:
		return 32u;
	case 1u:
		return 36u;
	case 2u:
		return 40u;
	case 3u:
		return 42u;
	case 4u:
		return 44u;
	default:
		return 48u;
	}
}

int
gta4l_gpu_smmu_decode(uint32_t id0, uint32_t id1, uint32_t id2,
    uint32_t window_bytes, struct gta4l_gpu_smmu_id *out)
{
	uint64_t total;

	if (out == NULL) {
		return GTA4L_GPU_INVALID;
	}
	memset(out, 0, sizeof(*out));
	out->nsmrg = id0 & 0xffu;
	out->exids = (id0 >> 8) & 1u;
	out->numirpt = (id0 >> 16) & 0xffu;
	out->sms = (id0 >> 27) & 1u;
	out->nts = (id0 >> 28) & 1u;
	out->s2ts = (id0 >> 29) & 1u;
	out->s1ts = (id0 >> 30) & 1u;
	out->numcb = id1 & 0xffu;
	out->nums2cb = (id1 >> 16) & 0xffu;
	out->numpage = 1u << (((id1 >> 28) & 0x7u) + 1u);
	out->pgshift = (id1 & (1u << 31)) != 0u ? 16u : 12u;
	out->ias_bits = gta4l_gpu_smmu_size_bits(id2);
	out->oas_bits = gta4l_gpu_smmu_size_bits(id2 >> 4);
	out->ubs_bits = gta4l_gpu_smmu_size_bits(id2 >> 8);
	out->ptfs_4k = (id2 >> 12) & 1u;
	/* Stage-1 input is bounded by the upstream bus size. */
	out->va_fits = out->ubs_bits >= 32u;
	out->gr1_offset = 1u << out->pgshift;
	out->cb_offset = out->numpage << out->pgshift;
	total = 2ull * ((uint64_t)out->numpage << out->pgshift);
	if (out->nsmrg == 0u || out->nsmrg > GTA4L_GPU_SMMU_MAX_SMR ||
	    out->numcb == 0u || out->numcb > out->numpage ||
	    out->numcb > GTA4L_GPU_SMMU_MAX_CB ||
	    total > window_bytes) {
		return GTA4L_GPU_INVALID;
	}
	out->layout_valid = 1u;
	return GTA4L_GPU_OK;
}

/* Returns 0 (never a context bank address) for an invalid bank. */
uint32_t
gta4l_gpu_smmu_cb_base(const struct gta4l_gpu_smmu_id *id, uint32_t cb)
{
	if (id == NULL || id->layout_valid == 0u || cb >= id->numcb) {
		return 0u;
	}
	return id->cb_offset + (cb << id->pgshift);
}

int
gta4l_gpu_smmu_smr_matches(uint32_t smr, uint32_t s2cr, int exids,
    uint32_t sid)
{
	uint32_t id = smr & 0xffffu;
	uint32_t mask = (smr >> 16) & 0xffffu;

	if (exids != 0) {
		if ((s2cr & GTA4L_GPU_SMMU_S2CR_EXIDVALID) == 0u) {
			return 0;
		}
	} else {
		if ((smr & GTA4L_GPU_SMMU_SMR_VALID) == 0u) {
			return 0;
		}
		id &= 0x7fffu;
		mask &= 0x7fffu;
	}
	return ((sid ^ id) & ~mask & 0xffffu) == 0u;
}

void
gta4l_gpu_smmu_s2cr_decode(uint32_t s2cr, struct gta4l_gpu_smmu_s2cr *out)
{
	if (out == NULL) {
		return;
	}
	out->type = (uint8_t)((s2cr >> 16) & 0x3u);
	out->cbndx = (uint8_t)(s2cr & 0xffu);
}

/* ---- Read-only SCM queries --------------------------------------------- */
uint64_t
gta4l_gpu_scm_function(uint32_t owner, uint32_t service, uint32_t command,
    int fast)
{
	uint64_t value = GTA4L_GPU_SCM_SMC64 |
	    ((uint64_t)(owner & 0x3fu) << 24) |
	    ((uint64_t)(service & 0xffu) << 8) | (command & 0xffu);

	if (fast != 0) {
		value |= GTA4L_GPU_SCM_FAST_CALL;
	}
	return value;
}

void
gta4l_gpu_scm_is_call_available(uint32_t service, uint32_t command,
    struct gta4l_gpu_scm_call *call)
{
	if (call == NULL) {
		return;
	}
	memset(call, 0, sizeof(*call));
	call->function = gta4l_gpu_scm_function(GTA4L_GPU_SCM_OWNER_SIP,
	    GTA4L_GPU_SCM_SVC_INFO, GTA4L_GPU_SCM_INFO_IS_CALL_AVAIL, 1);
	call->arginfo = 1u;
	call->args[0] = ((uint64_t)GTA4L_GPU_SCM_OWNER_SIP << 24) |
	    ((uint64_t)(service & 0xffu) << 8) | (command & 0xffu);
}

void
gta4l_gpu_scm_pas_supported(uint32_t pas_id, struct gta4l_gpu_scm_call *call)
{
	if (call == NULL) {
		return;
	}
	memset(call, 0, sizeof(*call));
	call->function = gta4l_gpu_scm_function(GTA4L_GPU_SCM_OWNER_SIP,
	    GTA4L_GPU_SCM_SVC_PIL, GTA4L_GPU_SCM_PAS_IS_SUPPORTED, 0);
	call->arginfo = 1u;
	call->args[0] = pas_id;
}

int
gta4l_gpu_scm_result_supported(int64_t status, uint64_t result)
{
	return status == 0 && result != 0u;
}

/* ---- Boot argument ------------------------------------------------------ */
int
gta4l_gpu_mode_supported(uint32_t mode)
{
	return mode == GTA4L_GPU_MODE_G1 || mode == GTA4L_GPU_MODE_G2 ||
	    mode == GTA4L_GPU_MODE_G3 || mode == GTA4L_GPU_MODE_G3B ||
	    mode == GTA4L_GPU_MODE_G4 || mode == GTA4L_GPU_MODE_NATIVE;
}
