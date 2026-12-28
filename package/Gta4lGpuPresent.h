/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * gta4l GPU presentation (gta4l-fb-gpu): the A610 2D-engine job that copies one compositor frame into the GOP scanout and
 * into the compositor's other surface (the display copy-back), BGRA8 linear to BGRA8 linear, 1:1.
 *
 * Header only and free of kernel types, so the host test (scripts/test-gta4l-gpu-present.c) builds the same words the kernel
 * submits. The sequence is NativeMetal's IbWriter::emit_a610_a2d_copy (cpp/pm4-a740/src/ib_writer.cpp: a610_a2d_begin, the
 * TPL1_A2D source with the 24.8 source window and UNK20|UNK22, a610_a2d_finish), which follows Mesa 85fda3b fd6_blitter.cc and
 * Turnip r2d_* for A6XX. The four format words are Mesa's BGRA8 words (NativeMetal test_a610_a2d_copy_formats_match_mesa).
 * G3b's kernel fill (Gta4lGpuHw.c gta4l_gpu_emit_2d_fill) ran the same setup and finish on this A610.
 *
 * Job layout: CACHE_INVALIDATE (UCHE: the source may still have lines of an earlier frame at the same GPU address), then per
 * copy the 2D setup (colour/depth CCU flush and invalidate, RM6_BLIT2DSCALE marker, WFI, the A610 magic registers once,
 * sysmem RB_CCU_CNTL), the source, window, destination and CP_BLIT(BLIT_OP_SCALE), and a colour CCU flush; a final WFI.
 * The ring's own fence (CACHE_FLUSH_TS) follows the job.
 *
 * Scan stamps (gta4l-fb-scan-trace and gta4l-fb-vsync, gta4l_present_job with opts->stamps): CP_REG_TO_MEM copies the 64-bit
 * CP_ALWAYS_ON_COUNTER (19.2 MHz, msm a6xx get_stats_counter) into three words: when the scanout copy starts (after the setup's
 * WFI), when it has finished (a WFI after its last CCU flush) and when the job ends (after the final WFI). The kernel compares
 * them with the DPU line counter it read just before the submission, so it knows where the scan was while the A610 wrote the
 * scanout.
 *
 * Bands (gta4l-fb-vsync, opts->strips): the scanout copy as up to GTA4L_PRESENT_MAX_STRIPS row bands, issued from the top band
 * down or, with opts->bottom_up, from the bottom band up. The first band is a whole copy restricted to its rows by the source
 * window and the destination rectangle; each later one only moves the window and the rectangle (Turnip r2d_coords for each
 * region of one copy) and runs CP_BLIT again, each band followed by a colour CCU flush so its rows leave the CCU before the
 * next band's. The order inside a band is the 2D engine's, so the bands are what fixes the order of the whole copy: a display
 * pipe that flips the frame vertically fetches it bottom to top, and one top-to-bottom copy then meets the scan wherever it
 * starts (gta4l_present_scan_tear), while bands in the fetch order can stay ahead of it (gta4l_present_scan_window).
 */
#ifndef GTA4L_GPU_PRESENT_H
#define GTA4L_GPU_PRESENT_H

#include <stdint.h>

/* At a missed DPU refresh, how far had the next displayed frame progressed?
 * Times are monotonic microseconds. An absent or overwritten IRQ timestamp
 * must not turn into a late compositor request. */
enum gta4l_present_stage {
	GTA4L_WAIT_REQUEST,
	GTA4L_WAIT_SWAP,
	GTA4L_WAIT_ARM,
	GTA4L_WAIT_LATCH,
	GTA4L_WAIT_UNKNOWN,
	GTA4L_WAIT_COUNT
};

static inline enum gta4l_present_stage
gta4l_present_stage_at(uint64_t prev, uint64_t tick, uint64_t request, uint64_t swap, uint64_t arm, uint64_t latch)
{
	if (!prev || tick <= prev || tick >= latch || !request || request > swap || swap > arm || arm > latch)
		return GTA4L_WAIT_UNKNOWN;
	if (tick < request) return GTA4L_WAIT_REQUEST;
	if (tick < swap) return GTA4L_WAIT_SWAP;
	if (tick < arm) return GTA4L_WAIT_ARM;
	return GTA4L_WAIT_LATCH;
}

/* A6XX registers (dword offsets, Mesa a6xx.xml). */
#define GTA4L_PRESENT_GRAS_A2D_BLT_CNTL 0x8400u
#define GTA4L_PRESENT_GRAS_A2D_SRC_XMIN 0x8401u	/* XMIN, XMAX, YMIN, YMAX */
#define GTA4L_PRESENT_GRAS_A2D_DEST_TL 0x8405u	/* TL, BR */
#define GTA4L_PRESENT_RB_A2D_BLT_CNTL 0x8c00u
#define GTA4L_PRESENT_RB_A2D_PIXEL_CNTL 0x8c01u
#define GTA4L_PRESENT_RB_A2D_DEST_BUFFER_INFO 0x8c17u	/* INFO, BASE lo, BASE hi, PITCH */
#define GTA4L_PRESENT_RB_A2D_DEST_FLAG_BUFFER_BASE 0x8c20u	/* BASE lo, BASE hi, PITCH */
#define GTA4L_PRESENT_RB_CCU_CNTL 0x8e07u
#define GTA4L_PRESENT_SP_A2D_OUTPUT_INFO 0xacc0u
#define GTA4L_PRESENT_TPL1_A2D_SRC_TEXTURE_INFO 0xb4c0u	/* INFO, SIZE, BASE lo, BASE hi, PITCH */
/* PM4 type-7 opcodes and A6XX event numbers (Mesa adreno_pm4.xml). */
#define GTA4L_PRESENT_CP_WAIT_FOR_IDLE 38u
#define GTA4L_PRESENT_CP_EXEC_CS 51u
#define GTA4L_PRESENT_CP_BLIT 44u
#define GTA4L_PRESENT_CP_LOAD_STATE6_FRAG 52u
#define GTA4L_PRESENT_CP_SET_DRAW_STATE 67u
#define GTA4L_PRESENT_CP_EVENT_WRITE 70u
#define GTA4L_PRESENT_CP_REG_TO_MEM 62u
#define GTA4L_PRESENT_CP_SET_MARKER 101u
#define GTA4L_PRESENT_RM6_COMPUTE 8u
#define GTA4L_PRESENT_BLIT_OP_SCALE 3u
#define GTA4L_PRESENT_RM6_BLIT2DSCALE 12u
#define GTA4L_PRESENT_PC_CCU_INVALIDATE_DEPTH 24u
#define GTA4L_PRESENT_PC_CCU_INVALIDATE_COLOR 25u
#define GTA4L_PRESENT_PC_CCU_FLUSH_DEPTH_TS 28u
#define GTA4L_PRESENT_PC_CCU_FLUSH_COLOR_TS 29u
#define GTA4L_PRESENT_CACHE_INVALIDATE 49u	/* 0x31, the A6XX variant */
#define GTA4L_PRESENT_CACHE_FLUSH_TS 4u	/* UCHE clean with timestamp, Mesa FD_CACHE_CLEAN on A6XX */
#define GTA4L_PRESENT_CP_ALWAYS_ON_COUNTER 0x0980u	/* 64-bit, readable from an IB (outside msm's a6xx CP_PROTECT ranges) */
/* BGRA8 UNORM, linear, colour swap WXYZ on both sides, write mask 0xf, R2D_UNORM8 (Mesa's words for this format). */
#define GTA4L_PRESENT_SRC_INFO_BGRA8 0x00500430u	/* FMT6_8_8_8_8_UNORM | WXYZ << 10 | UNK20 | UNK22 */
#define GTA4L_PRESENT_DST_INFO_BGRA8 0x00000430u	/* FMT6_8_8_8_8_UNORM | WXYZ << 10 */
#define GTA4L_PRESENT_BLT_CNTL_BGRA8 0x00f03000u	/* MASK 0xf, COLOR_FORMAT FMT6_8_8_8_8_UNORM, IFMT R2D_UNORM8 */
#define GTA4L_PRESENT_OUTPUT_INFO_BGRA8 0x0000f180u	/* MASK 0xf, COLOR_FORMAT FMT6_8_8_8_8_UNORM */
/* A610 sysmem CCU (G3b hardware value): colour cache at 0x2000 after one 8 KiB depth cache, no fast clear. */
#define GTA4L_PRESENT_CCU_CNTL_SYSMEM (1u | ((0x2000u >> 12) << 23))

#define GTA4L_PRESENT_MAX_COPIES 2u
#define GTA4L_PRESENT_STAMPS 3u	/* scanout copy start, scanout copy end, job end */
#define GTA4L_PRESENT_MAX_STRIPS 16u
/* 2 + 24 (magic, once) + per copy 19 (setup) + 38 (copy) + 1: 141 words for two copies; the stamps add 4 + 5 + 4, and each band
 * after the first 15 (window, rectangle, CP_BLIT, flush): 379 words for 16 bands, the copy-back and the stamps. */
#define GTA4L_PRESENT_IB_MAX_WORDS 384u

struct gta4l_present_copy {
	uint64_t src, dst;		/* GPU addresses, 64-byte aligned */
	uint32_t src_pitch, dst_pitch;	/* bytes, multiples of 64 */
	uint32_t width, height;		/* pixels (4 bytes each) */
	uint32_t wide;			/* 0 BGRA8; 1, 2 the same bytes as 8- or 16-byte integer texels (width a multiple of 2, 4) */
};

/* The 2D engine writes one texel per GPU clock whatever its size (gpu93: the BGRA8 scanout copy took 5.4 ms, 2.4 Mpx at 465 MHz),
 * so a copy that only moves bytes can move them as wider texels: FMT6_32_32_UINT or FMT6_32_32_32_32_UINT with R2D_INT32 and no
 * colour swap, as NativeMetal widens its linear buffer copies (emitter.cpp, B2tA2dPlan). The words: source info (format |
 * UNK20 | UNK22), destination info, RB/GRAS_A2D_BLT_CNTL (format << 8 | mask 0xf << 20 | ifmt << 24), SP_A2D_OUTPUT_INFO
 * (OUTPUT_IFMT_2D_UINT << 1 | format << 3 | mask 0xf << 12). */
static inline void
gta4l_present_formats(uint32_t wide, uint32_t *src, uint32_t *dst, uint32_t *blt, uint32_t *out)
{
	if (!wide) {
		*src = GTA4L_PRESENT_SRC_INFO_BGRA8;
		*dst = GTA4L_PRESENT_DST_INFO_BGRA8;
		*blt = GTA4L_PRESENT_BLT_CNTL_BGRA8;
		*out = GTA4L_PRESENT_OUTPUT_INFO_BGRA8;
		return;
	}
	const uint32_t fmt = wide == 1u ? 104u : 131u;	/* FMT6_32_32_UINT, FMT6_32_32_32_32_UINT */
	*src = fmt | 0x00500000u;
	*dst = fmt;
	*blt = (fmt << 8) | (0xfu << 20) | (7u << 24);	/* R2D_INT32 */
	*out = (2u << 1) | (fmt << 3) | (0xfu << 12);
}

static inline uint32_t
gta4l_present_parity(uint32_t value)
{
	value ^= value >> 16;
	value ^= value >> 8;
	value ^= value >> 4;
	value &= 0xfu;
	return (~0x6996u >> value) & 1u;
}

static inline uint32_t
gta4l_present_pkt4(uint32_t reg, uint32_t count)
{
	return 0x40000000u | (count & 0x7fu) | (gta4l_present_parity(count) << 7) | ((reg & 0x3ffffu) << 8) |
	    (gta4l_present_parity(reg) << 27);
}

static inline uint32_t
gta4l_present_pkt7(uint32_t opcode, uint32_t count)
{
	return 0x70000000u | (count & 0x3fffu) | (gta4l_present_parity(count) << 15) | ((opcode & 0x7fu) << 16) |
	    (gta4l_present_parity(opcode) << 23);
}

/* The 2D engine's limits: 64-byte bases and pitches (the pitch fields count 64-byte units: 15 bits for the source, 16 for
 * the destination), 14-bit destination coordinates, whole rows inside both pitches, no address wrap. */
static inline int
gta4l_present_copy_ok(const struct gta4l_present_copy *c)
{
	if (!c || c->wide > 2u || (c->width & ((1u << c->wide) - 1u)) || !c->src || !c->dst || ((c->src | c->dst) & 63u) ||
	    !c->src_pitch || !c->dst_pitch ||
	    ((c->src_pitch | c->dst_pitch) & 63u) || (c->src_pitch >> 6) > 0x7fffu || (c->dst_pitch >> 6) > 0xffffu ||
	    !c->width || !c->height || c->width > 0x4000u || c->height > 0x4000u ||
	    (uint64_t)c->width * 4u > c->src_pitch || (uint64_t)c->width * 4u > c->dst_pitch)
		return 0;
	const uint64_t src_span = (uint64_t)c->src_pitch * (c->height - 1u) + (uint64_t)c->width * 4u;
	const uint64_t dst_span = (uint64_t)c->dst_pitch * (c->height - 1u) + (uint64_t)c->width * 4u;
	return c->src <= UINT64_MAX - src_span && c->dst <= UINT64_MAX - dst_span;
}

struct gta4l_present_writer {
	uint32_t *words;
	uint32_t capacity, used;
	int failed;
};

static inline void
gta4l_present_put(struct gta4l_present_writer *w, uint32_t word)
{
	if (w->used >= w->capacity) {
		w->failed = 1;
		return;
	}
	w->words[w->used++] = word;
}

static inline void
gta4l_present_reg(struct gta4l_present_writer *w, uint32_t reg, const uint32_t *values, uint32_t count)
{
	gta4l_present_put(w, gta4l_present_pkt4(reg, count));
	for (uint32_t i = 0; i < count; ++i) gta4l_present_put(w, values[i]);
}

/* fd6_event_write() on A6XX: a *_TS event carries a timestamp write (to the job's scratch word). */
static inline void
gta4l_present_event(struct gta4l_present_writer *w, uint32_t event, uint64_t ts)
{
	const int stamped = event == GTA4L_PRESENT_PC_CCU_FLUSH_COLOR_TS || event == GTA4L_PRESENT_PC_CCU_FLUSH_DEPTH_TS ||
	    event == GTA4L_PRESENT_CACHE_FLUSH_TS;
	gta4l_present_put(w, gta4l_present_pkt7(GTA4L_PRESENT_CP_EVENT_WRITE, stamped ? 4u : 1u));
	gta4l_present_put(w, event & 0xffu);
	if (stamped) {
		gta4l_present_put(w, (uint32_t)ts);
		gta4l_present_put(w, (uint32_t)(ts >> 32));
		gta4l_present_put(w, 0u);
	}
}

/* CP_REG_TO_MEM of the always-on counter, 64-bit (CNT 2, 64B), to an 8-byte aligned word. */
static inline void
gta4l_present_stamp(struct gta4l_present_writer *w, uint64_t at)
{
	gta4l_present_put(w, gta4l_present_pkt7(GTA4L_PRESENT_CP_REG_TO_MEM, 3u));
	gta4l_present_put(w, GTA4L_PRESENT_CP_ALWAYS_ON_COUNTER | (2u << 18) | (1u << 30));
	gta4l_present_put(w, (uint32_t)at);
	gta4l_present_put(w, (uint32_t)(at >> 32));
}

/* a610_a2d_begin(): CCU clean and invalidate, the 2D marker, WFI, the A610 magic (first copy of the job), sysmem CCU. */
static inline void
gta4l_present_begin(struct gta4l_present_writer *w, uint64_t ts, int magic)
{
	static const uint32_t regs[12][2] = {
		{0x9804u, 0xfu},		/* PC_MODE_CNTL */
		{0x9805u, 0u},			/* PC_POWER_CNTL */
		{0xa0f8u, 0u},			/* VFD_POWER_CNTL */
		{0xb600u, 0u},			/* TPL1_DBG_ECO_CNTL */
		{0x8600u, 0u},			/* GRAS_DBG_ECO_CNTL */
		{0xae03u, 0u},			/* SP_CHICKEN_BITS */
		{0xae00u, 0u},			/* SP_DBG_ECO_CNTL */
		{0xbe04u, 0u},			/* HLSQ_DBG_ECO_CNTL */
		{0x9600u, 0u},			/* VPC_DBG_ECO_CNTL */
		{0x0e12u, 0x10000000u},		/* UCHE_UNKNOWN_0E12 */
		{0x8e04u, 0x04100000u},		/* RB_DBG_ECO_CNTL */
		{0x8e01u, 0x00000001u},		/* RB_RBP_CNTL */
	};
	gta4l_present_event(w, GTA4L_PRESENT_PC_CCU_FLUSH_COLOR_TS, ts);
	gta4l_present_event(w, GTA4L_PRESENT_PC_CCU_FLUSH_DEPTH_TS, ts);
	gta4l_present_event(w, GTA4L_PRESENT_PC_CCU_INVALIDATE_COLOR, 0u);
	gta4l_present_event(w, GTA4L_PRESENT_PC_CCU_INVALIDATE_DEPTH, 0u);
	gta4l_present_put(w, gta4l_present_pkt7(GTA4L_PRESENT_CP_SET_MARKER, 1u));
	gta4l_present_put(w, GTA4L_PRESENT_RM6_BLIT2DSCALE);
	gta4l_present_put(w, gta4l_present_pkt7(GTA4L_PRESENT_CP_WAIT_FOR_IDLE, 0u));
	for (unsigned i = 0; magic && i < 12u; ++i) gta4l_present_reg(w, regs[i][0], &regs[i][1], 1u);
	const uint32_t ccu = GTA4L_PRESENT_CCU_CNTL_SYSMEM;
	gta4l_present_reg(w, GTA4L_PRESENT_RB_CCU_CNTL, &ccu, 1u);
}

/* The source window (24.8) and destination rectangle of rows y0..y1-1 of a 1:1 copy (Turnip r2d_coords). */
static inline void
gta4l_present_coords(struct gta4l_present_writer *w, const struct gta4l_present_copy *c, uint32_t y0, uint32_t y1)
{
	const uint32_t texels = c->width >> c->wide;
	const uint32_t window[4] = {0u, ((texels - 1u) << 8) & 0x01ffff00u, (y0 << 8) & 0x01ffff00u,
	                            ((y1 - 1u) << 8) & 0x01ffff00u};
	const uint32_t rect[2] = {(y0 & 0x3fffu) << 16, ((texels - 1u) & 0x3fffu) | (((y1 - 1u) & 0x3fffu) << 16)};
	gta4l_present_reg(w, GTA4L_PRESENT_GRAS_A2D_SRC_XMIN, window, 4u);
	gta4l_present_reg(w, GTA4L_PRESENT_GRAS_A2D_DEST_TL, rect, 2u);
}

/* One 1:1 copy of rows y0..y1-1: emit_blit_src (source and its 24.8 window), emit_blit_setup, emit_blit_dst, CP_BLIT, colour
 * CCU flush. */
static inline void
gta4l_present_blit(struct gta4l_present_writer *w, const struct gta4l_present_copy *c, uint32_t y0, uint32_t y1, uint64_t ts)
{
	uint32_t src_info, dst_info, blt, out;
	gta4l_present_formats(c->wide, &src_info, &dst_info, &blt, &out);
	const uint32_t texels = c->width >> c->wide, pixel = 0u;
	const uint32_t src[5] = {src_info, (texels & 0x7fffu) | ((c->height & 0x7fffu) << 15),
	                         (uint32_t)c->src, (uint32_t)(c->src >> 32), (c->src_pitch >> 6) << 9};
	const uint32_t dst[4] = {dst_info, (uint32_t)c->dst, (uint32_t)(c->dst >> 32), c->dst_pitch >> 6};
	const uint32_t flags[3] = {0u, 0u, 0u};
	gta4l_present_reg(w, GTA4L_PRESENT_TPL1_A2D_SRC_TEXTURE_INFO, src, 5u);
	gta4l_present_coords(w, c, y0, y1);
	gta4l_present_reg(w, GTA4L_PRESENT_RB_A2D_BLT_CNTL, &blt, 1u);
	gta4l_present_reg(w, GTA4L_PRESENT_GRAS_A2D_BLT_CNTL, &blt, 1u);
	gta4l_present_reg(w, GTA4L_PRESENT_SP_A2D_OUTPUT_INFO, &out, 1u);
	gta4l_present_reg(w, GTA4L_PRESENT_RB_A2D_PIXEL_CNTL, &pixel, 1u);
	gta4l_present_reg(w, GTA4L_PRESENT_RB_A2D_DEST_BUFFER_INFO, dst, 4u);
	gta4l_present_reg(w, GTA4L_PRESENT_RB_A2D_DEST_FLAG_BUFFER_BASE, flags, 3u);
	gta4l_present_put(w, gta4l_present_pkt7(GTA4L_PRESENT_CP_BLIT, 1u));
	gta4l_present_put(w, GTA4L_PRESENT_BLIT_OP_SCALE);
	gta4l_present_event(w, GTA4L_PRESENT_PC_CCU_FLUSH_COLOR_TS, ts);
}

/* A later band of the copy gta4l_present_blit started: the same source, destination and 2D state, rows y0..y1-1. */
static inline void
gta4l_present_band(struct gta4l_present_writer *w, const struct gta4l_present_copy *c, uint32_t y0, uint32_t y1, uint64_t ts)
{
	gta4l_present_coords(w, c, y0, y1);
	gta4l_present_put(w, gta4l_present_pkt7(GTA4L_PRESENT_CP_BLIT, 1u));
	gta4l_present_put(w, GTA4L_PRESENT_BLIT_OP_SCALE);
	gta4l_present_event(w, GTA4L_PRESENT_PC_CCU_FLUSH_COLOR_TS, ts);
}

/* Options of gta4l_present_job. ts takes the CCU flush timestamps (an 8-byte aligned scratch word the GPU may write); stamps is
 * 0, or GTA4L_PRESENT_STAMPS 8-byte aligned words for the always-on counter stamps; strips (0 as 1) bands the scanout copy,
 * bottom_up issues the bands from the bottom one up. */
struct gta4l_present_opts {
	uint64_t ts, stamps;
	uint32_t strips;
	int bottom_up;
};

/* The whole job for 1..GTA4L_PRESENT_MAX_COPIES copies, copies[0] the scanout copy. Returns the words written, 0 for an invalid
 * copy or option or too small a buffer (nothing to submit). */
static inline uint32_t
gta4l_present_job(uint32_t *words, uint32_t capacity, const struct gta4l_present_copy *copies, uint32_t count,
    const struct gta4l_present_opts *o)
{
	struct gta4l_present_writer w = {words, capacity, 0u, 0};
	if (!words || !copies || !o || !count || count > GTA4L_PRESENT_MAX_COPIES || !o->ts || (o->ts & 7u) || (o->stamps & 7u) ||
	    o->stamps > UINT64_MAX - 8u * GTA4L_PRESENT_STAMPS || o->strips > GTA4L_PRESENT_MAX_STRIPS)
		return 0;
	for (uint32_t i = 0; i < count; ++i)
		if (!gta4l_present_copy_ok(&copies[i])) return 0;
	const uint32_t strips = o->strips ? o->strips : 1u, height = copies[0].height;
	if (strips > height) return 0;
	/* The bands of gta4l_present_scan_index: ceil(height / strips) rows each, the last band the short one. */
	const uint32_t h = (height + strips - 1u) / strips, bands = (height + h - 1u) / h;
	gta4l_present_event(&w, GTA4L_PRESENT_CACHE_INVALIDATE, 0u);
	for (uint32_t i = 0; i < count; ++i) {
		gta4l_present_begin(&w, o->ts, i == 0);
		if (i == 0 && o->stamps) gta4l_present_stamp(&w, o->stamps);
		if (i) {
			gta4l_present_blit(&w, &copies[i], 0u, copies[i].height, o->ts);
		} else {
			for (uint32_t k = 0; k < bands; ++k) {
				const uint32_t band = o->bottom_up ? bands - 1u - k : k, y0 = band * h;
				const uint32_t y1 = y0 + h < height ? y0 + h : height;
				if (k) gta4l_present_band(&w, &copies[0], y0, y1, o->ts);
				else gta4l_present_blit(&w, &copies[0], y0, y1, o->ts);
			}
		}
		if (i == 0 && o->stamps) {
			gta4l_present_put(&w, gta4l_present_pkt7(GTA4L_PRESENT_CP_WAIT_FOR_IDLE, 0u));
			gta4l_present_stamp(&w, o->stamps + 8u);
		}
	}
	gta4l_present_put(&w, gta4l_present_pkt7(GTA4L_PRESENT_CP_WAIT_FOR_IDLE, 0u));
	if (o->stamps) gta4l_present_stamp(&w, o->stamps + 16u);
	return w.failed ? 0u : w.used;
}

/* gta4l-fb-damage: a copy cut down to rows y..y+h-1 and columns x..x+w-1 of its frame, widened to whole 16-pixel (64-byte)
 * columns so both bases stay 64-byte aligned and a wide copy keeps whole texels, and clipped to the frame. 1 with the cut copy
 * in *out; 0 with *out = *full when the rectangle misses the frame or the copy is invalid (the caller copies all of it). */
static inline int
gta4l_present_copy_rect(const struct gta4l_present_copy *full, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
    struct gta4l_present_copy *out)
{
	if (!out) return 0;
	if (!full || !gta4l_present_copy_ok(full)) {
		if (full) *out = *full;
		return 0;
	}
	*out = *full;
	if (!w || !h || x >= full->width || y >= full->height) return 0;
	const uint32_t x0 = x & ~15u, y1 = h > full->height - y ? full->height : y + h;
	const uint32_t right = w > full->width - x ? full->width : x + w;
	const uint32_t x1 = right > ((full->width - 1u) & ~15u) ? full->width : (right + 15u) & ~15u;
	if ((x1 - x0) & ((1u << full->wide) - 1u)) return 0;
	out->src = full->src + (uint64_t)y * full->src_pitch + (uint64_t)x0 * 4u;
	out->dst = full->dst + (uint64_t)y * full->dst_pitch + (uint64_t)x0 * 4u;
	out->width = x1 - x0;
	out->height = y1 - y;
	return gta4l_present_copy_ok(out) ? 1 : (*out = *full, 0);
}

/* The job without stamps. */
static inline uint32_t
gta4l_present_ib(uint32_t *words, uint32_t capacity, const struct gta4l_present_copy *copies, uint32_t count,
    uint64_t ts)
{
	const struct gta4l_present_opts o = {ts, 0u, 1u, 0};
	return gta4l_present_job(words, capacity, copies, count, &o);
}

/* The scan model (gta4l-fb-scan-trace's tear prediction). The display fetches `rows` active rows once per refresh of `total`
 * lines of line_ns each: active line j is memory row j, or rows - 1 - j when the source pipe flips the frame vertically
 * (SSPP_SRC_OP_MODE FLIP_UD), and the pipe fetches it `lead` lines before the line counter reaches it. The scanout copy
 * writes the frame in `strips` bands of ceil(rows / strips) rows (the last one shorter), from the top band down or, with
 * bottom_up, from the bottom band up, each band's rows top to bottom (the 2D engine's order taken as row by row), at an even
 * rate over copy_ns. A row shows the new frame in a refresh when it was written before that refresh fetched it. */
struct gta4l_present_scan {
	uint32_t rows, total, line_ns, lead;
	int flip_ud;
	uint32_t strips;
	int bottom_up;
};

static inline int
gta4l_present_scan_ok(const struct gta4l_present_scan *s)
{
	return s && s->rows && s->total > s->rows && s->total <= 0x4000u && s->line_ns && s->line_ns <= 1000000u &&
	    s->lead < s->rows && s->strips && s->strips <= s->rows;
}

/* The position of active line j in the copy's write order (0 first). */
static inline uint32_t
gta4l_present_scan_index(const struct gta4l_present_scan *s, uint32_t j)
{
	const uint32_t row = s->flip_ud ? s->rows - 1u - j : j;
	if (!s->bottom_up) return row;
	const uint32_t h = (s->rows + s->strips - 1u) / s->strips, last = (s->rows - 1u) / h, band = row / h;
	/* From the bottom: the last (possibly short) band is written first, then each full band above it. */
	return band == last ? row - last * h : (s->rows - last * h) + (last - 1u - band) * h + row % h;
}

/* Which refreshes show parts of two frames when the copy starts start_ns after the first active line of refresh n
 * (0 <= start_ns < total * line_ns): bit 0 refresh n, bit 1 n + 1, bit 2 n + 2; 0 for a clean copy. *at is the first active
 * line at which the first torn refresh changes frame, rows when none does. */
static inline uint32_t
gta4l_present_scan_tear(const struct gta4l_present_scan *s, uint64_t start_ns, uint64_t copy_ns, uint32_t *at)
{
	uint32_t torn = 0, edge[3] = {0u, 0u, 0u};
	int top[3] = {0, 0, 0};
	if (at && s) *at = s->rows;
	if (!gta4l_present_scan_ok(s) || start_ns >= (uint64_t)s->total * s->line_ns || copy_ns > 1000000000ull) return 0;
	for (uint32_t j = 0; j < s->rows; ++j) {
		const uint64_t i = gta4l_present_scan_index(s, j);
		const int64_t written = (int64_t)(start_ns + (i + 1u) * copy_ns / s->rows);
		for (unsigned r = 0; r < 3u; ++r) {
			const int64_t fetched = ((int64_t)j - (int64_t)s->lead + (int64_t)r * s->total) * (int64_t)s->line_ns;
			const int fresh = written <= fetched;
			if (!j) top[r] = fresh;
			else if (fresh != top[r] && !(torn & (1u << r))) {
				torn |= 1u << r;
				edge[r] = j;
			}
		}
	}
	for (unsigned r = 0; at && r < 3u; ++r)
		if (torn & (1u << r)) {
			*at = edge[r];
			break;
		}
	return torn;
}

/* The copy starts (ns after the first active line of refresh n) the model shows clean for every scanout copy time from
 * copy_min_ns to copy_max_ns and every fetch lead from 0 to s->lead lines: refresh n fetches each row before the copy writes
 * it (lead 0 is the latest fetch) and refresh n + 1 after it (lead s->lead the earliest). Within a band a row's active line
 * and its write time are both linear in its place in the band, so the band's first and last rows bound it. A later write only
 * helps refresh n and hurts refresh n + 1, so the fastest copy bounds the start from below and the slowest from above. 1 and
 * [*lo_ns, *hi_ns] (0 <= lo, hi below one refresh) when there is such a start, 0 when there is none. */
static inline int
gta4l_present_scan_window(const struct gta4l_present_scan *s, uint64_t copy_min_ns, uint64_t copy_max_ns, int64_t *lo_ns,
    int64_t *hi_ns)
{
	if (!gta4l_present_scan_ok(s) || copy_min_ns > copy_max_ns || copy_max_ns > 1000000000ull || !lo_ns || !hi_ns) return 0;
	const int64_t line = s->line_ns, frame = (int64_t)s->total * line;
	const uint32_t h = (s->rows + s->strips - 1u) / s->strips, bands = (s->rows + h - 1u) / h;
	int64_t lo = 0, hi = frame - 1;
	uint32_t done = 0;
	for (uint32_t k = 0; k < bands; ++k) {
		const uint32_t band = s->bottom_up ? bands - 1u - k : k, r0 = band * h, n = r0 + h < s->rows ? h : s->rows - r0;
		for (unsigned e = 0; e < 2u; ++e) {
			const uint32_t row = e ? r0 + n - 1u : r0, i = done + (e ? n - 1u : 0u);
			const int64_t j = s->flip_ud ? (int64_t)s->rows - 1 - (int64_t)row : (int64_t)row;
			const int64_t early = (int64_t)((uint64_t)(i + 1u) * copy_min_ns / s->rows);
			const int64_t late = (int64_t)((uint64_t)(i + 1u) * copy_max_ns / s->rows);
			if (j * line - early + 1 > lo) lo = j * line - early + 1;
			if ((j - (int64_t)s->lead) * line + frame - late < hi) hi = (j - (int64_t)s->lead) * line + frame - late;
		}
		done += n;
	}
	if (lo > hi) return 0;
	*lo_ns = lo;
	*hi_ns = hi;
	return 1;
}

#endif /* GTA4L_GPU_PRESENT_H */
