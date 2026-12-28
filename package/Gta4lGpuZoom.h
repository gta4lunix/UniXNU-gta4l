/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Optional GTA4L display zoom geometry and SM6115 VIG0 QSEED3 scaler setup.
 *
 * The panel/GOP framebuffer stays 1200x2000. In opt-in zoom mode the Legacy display publishes a smaller
 * canvas (840x1400 at gta4l-zoom=70, 804x1340 at gta4l-zoom=67 / Balanced Zoomed, 720x1200 at gta4l-zoom=60): UIKit/CoreAnimation render that canvas
 * and copyback stays in canvas coordinates, while VIG0's QSEED3 block upscales each scanned surface to the
 * native panel. The register
 * values follow Linux dpu_6_3_sm6115.h (VIG0 = 0x4000, scaler block +0xa00, QSEED3 version 3.0) and
 * dpu_plane.c / dpu_hw_util.c: bilinear Y/RGB filter cfg 3 (DPU_SCALE_BIL, enum dpu_hw_filter_yuv) and
 * alpha filter 1, QSEED4 preload H=4/V=2 because version >= 0x3000, per-axis phase steps, and the
 * pixel-extension req-pixel registers.
 */
#ifndef GTA4L_GPU_ZOOM_H
#define GTA4L_GPU_ZOOM_H

#include <stdbool.h>
#include <stdint.h>

#define GTA4L_ZOOM_NATIVE 0u
#define GTA4L_ZOOM_60 60u
#define GTA4L_ZOOM_67 67u
#define GTA4L_ZOOM_70 70u
#define GTA4L_ZOOM_VIG_SCALER_OFF 0x0a00u
#define GTA4L_ZOOM_REG_COUNT 26u

struct Gta4lVigZoomReg {
	uint16_t off;
	uint32_t val;
};

/* Canvas dimensions published to userspace for a zoom percentage (0/100 = native). 70% (840x1400), 67% (804x1340) and 60% (720x1200) of a 1200x2000 panel are accepted. */
static inline bool gta4l_zoom_canvas(uint32_t percent, uint32_t phys_w, uint32_t phys_h, uint32_t *out_w,
                                     uint32_t *out_h)
{
	if (!out_w || !out_h || !phys_w || !phys_h || phys_w > 16384u || phys_h > 16384u) return false;
	if (percent == GTA4L_ZOOM_NATIVE || percent == 100u) {
		*out_w = phys_w;
		*out_h = phys_h;
		return true;
	}
	if (phys_w != 1200u || phys_h != 2000u) return false;
	if (percent == GTA4L_ZOOM_70) {
		*out_w = 840u;
		*out_h = 1400u;
		return true;
	}
	if (percent == GTA4L_ZOOM_67) {
		*out_w = 804u;
		*out_h = 1340u;
		return true;
	}
	if (percent == GTA4L_ZOOM_60) {
		*out_w = 720u;
		*out_h = 1200u;
		return true;
	}
	return false;
}

/* Default 128-byte-aligned BGRA8 stride used for the default surface and documented canvas padding. */
static inline uint32_t gta4l_zoom_stride(uint32_t width)
{
	return ((width * 4u) + 127u) & ~127u;
}

/* VIG0 QSEED3 scaling is admitted for native output or the 70% (840x1400) / 67% (804x1340) / 60% (720x1200) -> 1200x2000 upscales. */
static inline bool gta4l_zoom_scale_supported(uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h)
{
	if (!src_w || !src_h || !dst_w || !dst_h || src_w > 16384u || src_h > 16384u || dst_w > 16384u ||
	    dst_h > 16384u)
		return false;
	if (src_w == dst_w && src_h == dst_h) return true;
	if (dst_w != 1200u || dst_h != 2000u) return false;
	return (src_w == 840u && src_h == 1400u) || (src_w == 804u && src_h == 1340u) ||
	       (src_w == 720u && src_h == 1200u);
}

static inline uint32_t gta4l_zoom_phase_step(uint32_t src, uint32_t dst)
{
	if (!src || !dst) return 0u;
	const uint64_t value = ((uint64_t)1u << 21) * src / dst;
	return value > 0xffffffu ? 0xffffffu : (uint32_t)value;
}

static inline uint32_t gta4l_zoom_op_mode(bool alpha_enable)
{
	/* QSEED3 y_rgb_filter_cfg bits [17:16]: enum dpu_hw_filter_yuv BIL = 3 (1 is 2D_CIR). */
	uint32_t mode = (1u << 0) | (1u << 14) | (3u << 16) | (1u << 31);
	if (alpha_enable) mode |= (1u << 10) | (1u << 29);
	return mode;
}

/* Builds the full ordered save/restore/program register list for the VIG0 scaler transition. */
static inline uint32_t gta4l_vig_zoom_build(uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h,
                                            bool alpha_enable, struct Gta4lVigZoomReg out[GTA4L_ZOOM_REG_COUNT])
{
	const uint32_t src = (src_h << 16) | src_w;
	const uint32_t dst = (dst_h << 16) | dst_w;
	const uint32_t step_x = gta4l_zoom_phase_step(src_w, dst_w);
	const uint32_t step_y = gta4l_zoom_phase_step(src_h, dst_h);
	const uint32_t s = GTA4L_ZOOM_VIG_SCALER_OFF;
	const struct Gta4lVigZoomReg regs[GTA4L_ZOOM_REG_COUNT] = {
		{0x000u, src}, {0x008u, 0u}, {0x00cu, dst}, {0x010u, 0u},
		{(uint16_t)(s + 0x04u), gta4l_zoom_op_mode(alpha_enable)},
		{(uint16_t)(s + 0x10u), step_x}, {(uint16_t)(s + 0x14u), step_y},
		{(uint16_t)(s + 0x18u), step_x}, {(uint16_t)(s + 0x1cu), step_y},
		{(uint16_t)(s + 0x20u), 0x02040204u},
		{(uint16_t)(s + 0x40u), src}, {(uint16_t)(s + 0x44u), src}, {(uint16_t)(s + 0x48u), dst},
		{(uint16_t)(s + 0x90u), 0u}, {(uint16_t)(s + 0x94u), 0u},
		{(uint16_t)(s + 0x98u), 0u}, {(uint16_t)(s + 0x9cu), 0u},
		{0x100u, 0u}, {0x104u, 0u}, {0x108u, src},
		{0x110u, 0u}, {0x114u, 0u}, {0x118u, src},
		{0x120u, 0u}, {0x124u, 0u}, {0x128u, src},
	};
	for (uint32_t i = 0; i < GTA4L_ZOOM_REG_COUNT; ++i) out[i] = regs[i];
	return GTA4L_ZOOM_REG_COUNT;
}

#endif
