/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * gta4l-fb-cs=1 (gpu204): A610 compute copyback for the flip path. One fixed A610 (0x06010000) IR3 compute shader
 * copies a linear rectangle 128 bits at a time, one 16-byte vector per invocation, with coalesced 128-bit loads and
 * stores. It replaces the A2D copy in flipBackSubmit for large, non-overlapping linear copies; unsupported, small or
 * overlapping geometry and unavailable compute resources fall back to the existing wide A2D job.
 *
 * The shader is compiled offline from NIR for A610 (Mesa 85fda3b36405, chip 0x06010000, IR3_SINGLE_ONLY,
 * load_shader_consts_via_preamble=false) with a 64x1x1 workgroup and four reserved push-constant vec4s. Its only
 * inputs are constant-RAM words at c0..c2:
 *   c0 = src address lo, hi; dst address lo, hi
 *   c1 = src pitch in dwords, dst pitch in dwords, rectangle width in 16-byte vectors, 0
 *   c2..c3 = 0
 * Thread (local x, group x/y) has vec = group.x * 64 + local.x and row = group.y. It returns when vec >= width_vecs,
 * otherwise loads four 32-bit words at src + 4 * (row * src_pitch_dw + vec * 4) and stores them at the same offset in
 * dst (ldg.a.u32 r0.x, ..., 4 / stg.a.u32 g[...], r0.x, 4). The dispatch grid is
 * ((width_vecs + 63) / 64, height, 1). The binary is 64 dwords (two 128-byte instruction blocks), SHA-256
 * 7e6481c8cf284157058753bbcd46e8526791396c69d721ac6ef75e979b316488; metadata: max_reg=2, max_half_reg=-1,
 * branchstack=2, shared=0, pvt=0, double_threadsize=false, local_id_reg=r0.x, wg_id_reg=r48.x, no immediate constants.
 *
 * The PM4 sequence below is the A610 compute batch emitted by NativeMetal's pm4-a740 for this pipeline (static init
 * from IbWriter::ensure_a610_3d_static_init and compute state from emit_compute_pipeline_state), preceded by a full
 * A6XX cache barrier so earlier compositor writes are visible, and followed by a WFI. The ring's own CACHE_FLUSH_TS
 * fence publishes the compute writes. CP_ALWAYS_ON_COUNTER stamps at the copy-back scratch offsets start before the
 * compute state load and end after the dispatch, matching flipBackSubmit's existing CP measurements.
 */
#ifndef GTA4L_GPU_CS_H
#define GTA4L_GPU_CS_H

#include "Gta4lGpuPresent.h"

#define GTA4L_CS_IB_MAX_WORDS 384u
#define GTA4L_CS_MIN_BYTES (16u * 1024u)	/* smaller rectangles and dirty cuts stay on the A2D engine */
#define GTA4L_CS_SIZE 256u
#define GTA4L_CS_SIZEDWORDS 64u
#define GTA4L_CS_INSTRLEN 2u
#define GTA4L_CS_CONSTLEN 4u
#define GTA4L_CS_LOCAL_SIZE 64u

static const uint32_t gta4l_cs_bin[64] = {
    0x200600c0u,0x46d00005u,0x00000004u,0x20244003u,0x00000005u,0x20244004u,0x00000000u,0x00000000u,
    0x00000005u,0x42180805u,0x10060005u,0x42bb08f8u,0x00000000u,0x00000200u,0x00000013u,0x00800000u,
    0x000000c1u,0x200cc007u,0x000300c1u,0x46500006u,0x20020005u,0x46d00005u,0x000600c1u,0x61818003u,
    0x00000000u,0x202cc009u,0x00031004u,0x61838003u,0x00000001u,0x202cc00au,0x000400c1u,0x46500808u,
    0x00050003u,0x42100003u,0x000800c1u,0x61820804u,0x00041005u,0x61838007u,0x00000002u,0x202cc004u,
    0x00000000u,0x00000100u,0x04c24007u,0xc0060000u,0x00050007u,0x42100007u,0x00000003u,0x202cc005u,
    0x00000000u,0x00000500u,0x04800000u,0xd0d60907u,0x00000000u,0x0b000000u,0x00000000u,0x00000000u,
    0x00000000u,0x00000000u,0x00000000u,0x00000000u,0x00000000u,0x00000000u,0x00000000u,0x00000000u,

};

struct gta4l_cs_opts {
	uint64_t ts, stamps;
};

/* Whether copy is safe and worthwhile for the compute path: a linear 1:1 copy whose rows are whole 16-byte vectors,
 * at least GTA4L_CS_MIN_BYTES, and whose padded source and destination spans do not overlap. */
static inline int
gta4l_cs_eligible(const struct gta4l_present_copy *c)
{
	if (!c || !gta4l_present_copy_ok(c)) return 0;
	const uint32_t vecs = c->width >> 2;
	if ((c->width & 3u) || !vecs || (c->src & 15u) || (c->dst & 15u) || (c->src_pitch & 3u) || (c->dst_pitch & 3u))
		return 0;
	if ((uint64_t)c->width * c->height * 4u < GTA4L_CS_MIN_BYTES) return 0;
	if (c->height > 65535u || (vecs + GTA4L_CS_LOCAL_SIZE - 1u) / GTA4L_CS_LOCAL_SIZE > 65535u) return 0;
	const uint64_t src_dw = c->src_pitch >> 2, dst_dw = c->dst_pitch >> 2;
	const uint64_t src_span = (uint64_t)src_dw * (c->height - 1u) + vecs * 4u;
	const uint64_t dst_span = (uint64_t)dst_dw * (c->height - 1u) + vecs * 4u;
	if (src_span >= UINT64_C(0x40000000) || dst_span >= UINT64_C(0x40000000)) return 0;
	/* Row offsets are 32-bit dwords in the shader; keep them below 2^30 so the byte shift cannot wrap. */
	const uint64_t src_last = src_span + 3u, dst_last = dst_span + 3u;
	if (src_last >= UINT64_C(0x40000000) || dst_last >= UINT64_C(0x40000000)) return 0;
	const uint64_t src_bytes = (uint64_t)c->src_pitch * (c->height - 1u) + (uint64_t)c->width * 4u;
	const uint64_t dst_bytes = (uint64_t)c->dst_pitch * (c->height - 1u) + (uint64_t)c->width * 4u;
	if (c->src < c->dst + dst_bytes && c->dst < c->src + src_bytes) return 0;
	return 1;
}

/* The A610 compute copyback job for one eligible copy. Returns the words written, or 0 for an invalid copy/option,
 * misaligned shader address or too small a buffer; nothing is submitted then. */
static inline uint32_t
gta4l_cs_job(uint32_t *words, uint32_t capacity, const struct gta4l_present_copy *c, uint64_t shader_iova,
    const struct gta4l_cs_opts *o)
{
	struct gta4l_present_writer w = {words, capacity, 0u, 0};
	if (!words || !c || !o || !gta4l_cs_eligible(c) || !shader_iova || (shader_iova & 0x7fu) ||
	    !o->ts || (o->ts & 7u) || (o->stamps & 7u))
		return 0;
	/* A6XX static init from the A610 compute batch: magic regs then the non-A702 static registers, once. */
	static const uint32_t magic[][2] = {
		{0x9804u, 0x0000000fu}, {0x9805u, 0u}, {0xa0f8u, 0u}, {0xb600u, 0u}, {0x8600u, 0u},
		{0xae03u, 0u}, {0xae00u, 0u}, {0xbe04u, 0u}, {0x9600u, 0u}, {0x0e12u, 0x10000000u},
		{0x8e04u, 0x04100000u}, {0x8e01u, 0x00000001u},
	};
	static const uint32_t init_regs[][2] = {
		{0xae04u, 0u}, {0xae0fu, 0x3fu}, {0xb605u, 0x44u}, {0xbe00u, 0x80u}, {0xbe01u, 0u},
		{0xab20u, 0u}, {0xb182u, 0u}, {0xbb11u, 0u}, {0xa9a8u, 0u}, {0xab00u, 0x5u},
		{0xa009u, 0x3u}, {0x8811u, 0x10u}, {0x8110u, 0u}, {0x8818u, 0u}, {0x8819u, 0u},
		{0x881au, 0u}, {0x881bu, 0u}, {0x881cu, 0u}, {0x881du, 0u}, {0x881eu, 0u},
		{0x88f0u, 0u}, {0x9236u, 0u}, {0x9300u, 0u}, {0x9306u, 0x1u}, {0xb183u, 0u},
		{0x80afu, 0u}, {0x8099u, 0u}, {0x980au, 0u}, {0x9210u, 0u}, {0x9211u, 0u},
		{0x9602u, 0u}, {0x9e72u, 0u}, {0xb309u, 0xa2u}, {0xb986u, 0xfcu}, {0xa007u, 0u},
		{0x8864u, 0u}, {0xb800u, 0x102u}, {0x8e07u, 0x01000001u},
	};
	/* Compute pipeline state for the fixed shader (constlen 4, full_regs 3, branchstack 2, THREAD64 wave). */
	static const uint32_t cs_state[][2] = {
		{0xab00u, 0x5u}, {0xbb08u, 0x60u}, {0xb987u, 0x101u}, {0xa9bbu, 0x100u},
		{0xa9b0u, 0x80104180u}, {0xa9bcu, 0x2u}, {0xa9b3u, 0u}, {0xa9b6u, 0u},
		{0xa9b9u, 0u}, {0xa9bdu, 0u}, {0xa9b1u, 0x1u}, {0xb997u, 0x00fcfcc0u},
		{0xb998u, 0x2fcu}, {0xb980u, 0u},
	};
	/* Full A6XX barrier before compute: clean CCU colour/depth and UCHE, wait, then invalidate colour/depth and UCHE. */
	gta4l_present_event(&w, GTA4L_PRESENT_PC_CCU_FLUSH_COLOR_TS, o->ts);
	gta4l_present_event(&w, GTA4L_PRESENT_PC_CCU_FLUSH_DEPTH_TS, o->ts);
	gta4l_present_event(&w, GTA4L_PRESENT_CACHE_FLUSH_TS, o->ts);
	gta4l_present_put(&w, gta4l_present_pkt7(GTA4L_PRESENT_CP_WAIT_FOR_IDLE, 0u));
	gta4l_present_event(&w, GTA4L_PRESENT_PC_CCU_INVALIDATE_COLOR, 0u);
	gta4l_present_event(&w, GTA4L_PRESENT_PC_CCU_INVALIDATE_DEPTH, 0u);
	gta4l_present_event(&w, GTA4L_PRESENT_CACHE_INVALIDATE, 0u);
	uint32_t v = 0x000fffffu;	/* SP_UPDATE_CNTL: all stages, UAV and bindless state */
	gta4l_present_reg(&w, 0xbb08u, &v, 1u);
	gta4l_present_put(&w, gta4l_present_pkt7(GTA4L_PRESENT_CP_WAIT_FOR_IDLE, 0u));
	for (unsigned i = 0; i < sizeof magic / sizeof magic[0]; ++i)
		gta4l_present_reg(&w, magic[i][0], &magic[i][1], 1u);
	for (unsigned i = 0; i < sizeof init_regs / sizeof init_regs[0]; ++i)
		gta4l_present_reg(&w, init_regs[i][0], &init_regs[i][1], 1u);
	{
		const uint32_t dis[3] = {0x00040000u, 0u, 0u};	/* CP_SET_DRAW_STATE disable all groups */
		gta4l_present_put(&w, gta4l_present_pkt7(GTA4L_PRESENT_CP_SET_DRAW_STATE, 3u));
		for (unsigned i = 0; i < 3u; ++i) gta4l_present_put(&w, dis[i]);
	}
	if (o->stamps) gta4l_present_stamp(&w, o->stamps);
	for (unsigned i = 0; i < sizeof cs_state / sizeof cs_state[0]; ++i)
		gta4l_present_reg(&w, cs_state[i][0], &cs_state[i][1], 1u);
	const uint32_t base[2] = {(uint32_t)shader_iova, (uint32_t)(shader_iova >> 32)};
	gta4l_present_reg(&w, 0xa9b4u, base, 2u);	/* SP_CS_BASE */
	const uint32_t pvt[2] = {0u, 0u};
	gta4l_present_reg(&w, 0xa9b7u, pvt, 2u);	/* SP_CS_PVT_MEM_BASE */
	gta4l_present_put(&w, gta4l_present_pkt7(GTA4L_PRESENT_CP_LOAD_STATE6_FRAG, 3u));
	gta4l_present_put(&w, 0x00b60000u);	/* ST6_SHADER, SS6_INDIRECT, SB6_CS_SHADER, 2 blocks */
	gta4l_present_put(&w, base[0]);
	gta4l_present_put(&w, base[1]);
	uint32_t cd[16] = {0};
	cd[0] = (uint32_t)c->src; cd[1] = (uint32_t)(c->src >> 32);
	cd[2] = (uint32_t)c->dst; cd[3] = (uint32_t)(c->dst >> 32);
	cd[4] = c->src_pitch >> 2; cd[5] = c->dst_pitch >> 2; cd[6] = c->width >> 2;
	gta4l_present_put(&w, gta4l_present_pkt7(GTA4L_PRESENT_CP_LOAD_STATE6_FRAG, 3u + 16u));
	gta4l_present_put(&w, 0x01344000u);	/* ST6_CONSTANTS, SS6_DIRECT, SB6_CS_SHADER, 4 units */
	gta4l_present_put(&w, 0u);
	gta4l_present_put(&w, 0u);
	for (unsigned i = 0; i < 16u; ++i) gta4l_present_put(&w, cd[i]);
	gta4l_present_put(&w, gta4l_present_pkt7(GTA4L_PRESENT_CP_SET_MARKER, 1u));
	gta4l_present_put(&w, GTA4L_PRESENT_RM6_COMPUTE);
	const uint32_t vecs = c->width >> 2;
	const uint32_t gx = (vecs + GTA4L_CS_LOCAL_SIZE - 1u) / GTA4L_CS_LOCAL_SIZE, gy = c->height;
	const uint32_t nd[7] = {0x000000ffu, gx * GTA4L_CS_LOCAL_SIZE, 0u, gy, 0u, 1u, 0u};
	gta4l_present_reg(&w, 0x0b990u, nd, 7u);	/* SP_CS_NDRANGE_0..6 */
	const uint32_t exec[4] = {0u, gx, gy, 1u};
	gta4l_present_put(&w, gta4l_present_pkt7(GTA4L_PRESENT_CP_EXEC_CS, 4u));
	for (unsigned i = 0; i < 4u; ++i) gta4l_present_put(&w, exec[i]);
	gta4l_present_put(&w, gta4l_present_pkt7(GTA4L_PRESENT_CP_WAIT_FOR_IDLE, 0u));
	if (o->stamps) {
		gta4l_present_stamp(&w, o->stamps + 8u);
		gta4l_present_put(&w, gta4l_present_pkt7(GTA4L_PRESENT_CP_WAIT_FOR_IDLE, 0u));
		gta4l_present_stamp(&w, o->stamps + 16u);
	}
	return w.failed ? 0u : w.used;
}

#endif /* GTA4L_GPU_CS_H */
