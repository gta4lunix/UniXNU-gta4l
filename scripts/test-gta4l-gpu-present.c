// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for package/Gta4lGpuPresent.h, the A610 2D-engine job of the GPU presentation (gta4l-fb-gpu): the job for the
// production geometry word for word, its Mesa register values, the PM4 headers against Gta4lGpuHw.c's encoders, the packet
// walk, and every refusal. The 141 words were checked against NativeMetal's IbWriter::emit_a610_a2d_copy (identical apart from
// the leading CACHE_INVALIDATE and the trailing WFI) and against Mesa 85fda3b's generated pack functions (docs/gpu-audit.md).
#include <stdio.h>
#include <stdbool.h>
#include <string.h>

#include "Gta4lGpuHw.h"
#include "Gta4lGpuPresent.h"
#include "frame-pulse.h"

static unsigned checks, failures;
#define CHECK(cond) do { ++checks; if (!(cond)) { ++failures; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); } } while (0)

// backboardd's surfaces (1200x2000, stride 4864) and the GOP scanout (pitch 4800) at the kernel-VM addresses of
// Gta4lGpuNative.cpp: surface slots from 4 GiB + 64 MiB, the scanout at 4 GiB + 16 MiB, timestamps in the kernel scratch page.
#define SRC 0x104000000ull
#define SCANOUT 0x101000000ull
#define BACK 0x108000000ull
#define TS 0x302f00ull
#define STAMPS 0x302f40ull
#define BACK_STAMPS 0x302f60ull

static const uint32_t golden[141] = {
	0x70460001u, 0x00000031u, 0x70460004u, 0x0000001du, 0x00302f00u, 0x00000000u,
	0x00000000u, 0x70460004u, 0x0000001cu, 0x00302f00u, 0x00000000u, 0x00000000u,
	0x70460001u, 0x00000019u, 0x70460001u, 0x00000018u, 0x70e50001u, 0x0000000cu,
	0x70268000u, 0x48980401u, 0x0000000fu, 0x40980501u, 0x00000000u, 0x40a0f801u,
	0x00000000u, 0x40b60001u, 0x00000000u, 0x40860001u, 0x00000000u, 0x40ae0301u,
	0x00000000u, 0x40ae0001u, 0x00000000u, 0x40be0401u, 0x00000000u, 0x48960001u,
	0x00000000u, 0x400e1201u, 0x10000000u, 0x408e0401u, 0x04100000u, 0x408e0101u,
	0x00000001u, 0x408e0701u, 0x01000001u, 0x48b4c085u, 0x00500430u, 0x03e804b0u,
	0x04000000u, 0x00000001u, 0x00009800u, 0x40840104u, 0x00000000u, 0x0004af00u,
	0x00000000u, 0x0007cf00u, 0x48840502u, 0x00000000u, 0x07cf04afu, 0x408c0001u,
	0x00f03000u, 0x48840001u, 0x00f03000u, 0x48acc001u, 0x0000f180u, 0x488c0101u,
	0x00000000u, 0x408c1704u, 0x00000430u, 0x01000000u, 0x00000001u, 0x0000004bu,
	0x488c2083u, 0x00000000u, 0x00000000u, 0x00000000u, 0x702c0001u, 0x00000003u,
	0x70460004u, 0x0000001du, 0x00302f00u, 0x00000000u, 0x00000000u, 0x70460004u,
	0x0000001du, 0x00302f00u, 0x00000000u, 0x00000000u, 0x70460004u, 0x0000001cu,
	0x00302f00u, 0x00000000u, 0x00000000u, 0x70460001u, 0x00000019u, 0x70460001u,
	0x00000018u, 0x70e50001u, 0x0000000cu, 0x70268000u, 0x408e0701u, 0x01000001u,
	0x48b4c085u, 0x00500430u, 0x03e804b0u, 0x04000000u, 0x00000001u, 0x00009800u,
	0x40840104u, 0x00000000u, 0x0004af00u, 0x00000000u, 0x0007cf00u, 0x48840502u,
	0x00000000u, 0x07cf04afu, 0x408c0001u, 0x00f03000u, 0x48840001u, 0x00f03000u,
	0x48acc001u, 0x0000f180u, 0x488c0101u, 0x00000000u, 0x408c1704u, 0x00000430u,
	0x08000000u, 0x00000001u, 0x0000004cu, 0x488c2083u, 0x00000000u, 0x00000000u,
	0x00000000u, 0x702c0001u, 0x00000003u, 0x70460004u, 0x0000001du, 0x00302f00u,
	0x00000000u, 0x00000000u, 0x70268000u,
};

// The index of the value word of the nth PKT4 to reg, or -1.
static int
reg_at(const uint32_t *w, uint32_t n, uint32_t reg, unsigned nth)
{
	for (uint32_t i = 0; i < n;) {
		const uint32_t h = w[i];
		if ((h >> 28) == 4u) {
			if (((h >> 8) & 0x3ffffu) == reg && nth-- == 0) return (int)i + 1;
			i += 1u + (h & 0x7fu);
		} else {
			i += 1u + (h & 0x3fffu);
		}
	}
	return -1;
}

// Walks the stream: every header has type 4 or 7 and good parity, and the last packet ends exactly at n. Counts opcodes.
static int
walk(const uint32_t *w, uint32_t n, unsigned *blits, unsigned *events, unsigned *wfis)
{
	uint32_t i = 0;
	*blits = *events = *wfis = 0;
	while (i < n) {
		const uint32_t h = w[i];
		if ((h >> 28) == 4u) {
			const uint32_t reg = (h >> 8) & 0x3ffffu, count = h & 0x7fu;
			if (h != gta4l_pm4_type4(reg, count) || !count) return 0;
			i += 1u + count;
		} else if ((h >> 28) == 7u) {
			const uint32_t op = (h >> 16) & 0x7fu, count = h & 0x3fffu;
			if (h != gta4l_pm4_type7(op, count)) return 0;
			if (op == GTA4L_PRESENT_CP_BLIT) ++*blits;
			if (op == GTA4L_PRESENT_CP_EVENT_WRITE) ++*events;
			if (op == GTA4L_PRESENT_CP_WAIT_FOR_IDLE) ++*wfis;
			i += 1u + count;
		} else {
			return 0;
		}
	}
	return i == n;
}

// The header index of the nth type-7 packet with opcode op, or -1.
static int
op_at(const uint32_t *w, uint32_t n, uint32_t op, unsigned nth)
{
	for (uint32_t i = 0; i < n;) {
		const uint32_t h = w[i];
		if ((h >> 28) == 4u) {
			i += 1u + (h & 0x7fu);
		} else {
			if (((h >> 16) & 0x7fu) == op && nth-- == 0) return (int)i;
			i += 1u + (h & 0x3fffu);
		}
	}
	return -1;
}

static uint32_t
build(uint32_t *w, uint32_t capacity, struct gta4l_present_copy a, int two, struct gta4l_present_copy b, uint64_t ts)
{
	const struct gta4l_present_copy c[2] = {a, b};
	return gta4l_present_ib(w, capacity, c, two ? 2u : 1u, ts);
}

int
main(void)
{
	CHECK(!gta4lAuditActive(0, 0) && !gta4lAuditActive(0, 1279));
	CHECK(gta4lAuditActive(1, 0) && gta4lAuditActive(1, 1280));
	CHECK(gta4lAuditActive(2, 0) && gta4lAuditActive(2, 1279));
	CHECK(!gta4lAuditActive(2, 1280) && !gta4lAuditActive(2, 4096));
	CHECK(gta4lNearBlack(0xff0f0f0fu) && gta4lNearBlack(0));
	CHECK(!gta4lNearBlack(0x00100000u) && !gta4lNearBlack(0x1000u) && !gta4lNearBlack(0x10u));
	uint8_t state = 0;
	CHECK(!gta4lBlackPulse(&state, 950, 950));
	CHECK(!gta4lBlackPulse(&state, 0, 950));
	for (unsigned n = 1; n <= 5; n++) {
		for (unsigned i = 0; i < n; i++) CHECK(!gta4lBlackPulse(&state, 713, 950));
		CHECK(gta4lBlackPulse(&state, 237, 950) == (n <= 3));
	}
	CHECK(!gta4lBlackPulse(&state, 712, 950));
	CHECK(!gta4lBlackPulse(&state, 0, 950));
	CHECK(!gta4lBlackPulse(&state, 0, 0) && state == 0);

	// One long frame may miss several refreshes at different stages.
	CHECK(gta4l_present_stage_at(100, 200, 250, 350, 450, 600) == GTA4L_WAIT_REQUEST);
	CHECK(gta4l_present_stage_at(100, 300, 250, 350, 450, 600) == GTA4L_WAIT_SWAP);
	CHECK(gta4l_present_stage_at(100, 400, 250, 350, 450, 600) == GTA4L_WAIT_ARM);
	CHECK(gta4l_present_stage_at(100, 500, 250, 350, 450, 600) == GTA4L_WAIT_LATCH);
	// Queued before the prior latch, and already finished when accepted.
	CHECK(gta4l_present_stage_at(100, 200, 50, 250, 250, 300) == GTA4L_WAIT_SWAP);
	CHECK(gta4l_present_stage_at(100, 250, 50, 250, 250, 300) == GTA4L_WAIT_LATCH);
	CHECK(gta4l_present_stage_at(100, 100, 50, 150, 200, 300) == GTA4L_WAIT_UNKNOWN);
	CHECK(gta4l_present_stage_at(100, 400, 50, 150, 200, 300) == GTA4L_WAIT_UNKNOWN);
	CHECK(gta4l_present_stage_at(100, 200, 0, 150, 200, 300) == GTA4L_WAIT_UNKNOWN);
	CHECK(gta4l_present_stage_at(100, 200, 160, 150, 200, 300) == GTA4L_WAIT_UNKNOWN);
	CHECK(gta4l_present_stage_at(100, 200, 120, 210, 200, 300) == GTA4L_WAIT_UNKNOWN);
	CHECK(gta4l_present_stage_at(100, 200, 120, 150, 310, 300) == GTA4L_WAIT_UNKNOWN);

	const struct gta4l_present_copy scan = {SRC, SCANOUT, 4864u, 4800u, 1200u, 2000u, 0u};
	const struct gta4l_present_copy back = {SRC, BACK, 4864u, 4864u, 1200u, 2000u, 0u};
	uint32_t w[GTA4L_PRESENT_IB_MAX_WORDS + 8];
	unsigned blits, events, wfis;

	// The production job, word for word.
	memset(w, 0xa5, sizeof w);
	uint32_t n = build(w, GTA4L_PRESENT_IB_MAX_WORDS, scan, 1, back, TS);
	CHECK(n == 141u);
	CHECK(n <= GTA4L_PRESENT_IB_MAX_WORDS);
	CHECK(!memcmp(w, golden, sizeof golden));
	CHECK(w[141] == 0xa5a5a5a5u);
	CHECK(walk(w, n, &blits, &events, &wfis));
	CHECK(blits == 2u && events == 1u + 2u * 4u + 2u && wfis == 3u);

	// The geometry rules the job relies on: both pitches are whole 64-byte units, the rows fit.
	CHECK(4864u % 64u == 0u && 4800u % 64u == 0u && 1200u * 4u <= 4800u);

	// Mesa's register values (a6xx.xml field packing) for both copies.
	for (unsigned k = 0; k < 2; ++k) {
		const int s = reg_at(w, n, GTA4L_PRESENT_TPL1_A2D_SRC_TEXTURE_INFO, k);
		const int win = reg_at(w, n, GTA4L_PRESENT_GRAS_A2D_SRC_XMIN, k);
		const int r = reg_at(w, n, GTA4L_PRESENT_GRAS_A2D_DEST_TL, k);
		const int d = reg_at(w, n, GTA4L_PRESENT_RB_A2D_DEST_BUFFER_INFO, k);
		const int b = reg_at(w, n, GTA4L_PRESENT_RB_A2D_BLT_CNTL, k);
		const int g = reg_at(w, n, GTA4L_PRESENT_GRAS_A2D_BLT_CNTL, k);
		const int o = reg_at(w, n, GTA4L_PRESENT_SP_A2D_OUTPUT_INFO, k);
		const int f = reg_at(w, n, GTA4L_PRESENT_RB_A2D_DEST_FLAG_BUFFER_BASE, k);
		CHECK(s > 0 && win > 0 && r > 0 && d > 0 && b > 0 && g > 0 && o > 0 && f > 0);
		if (s < 0 || win < 0 || r < 0 || d < 0 || b < 0 || g < 0 || o < 0 || f < 0) break;
		// FMT6_8_8_8_8_UNORM (48), TILE6_LINEAR, WXYZ, MSAA_ONE, UNK20, UNK22.
		CHECK(w[s] == (48u | (1u << 10) | (1u << 20) | (1u << 22)));
		CHECK(w[s + 1] == (1200u | (2000u << 15)));
		CHECK(w[s + 2] == (uint32_t)SRC && w[s + 3] == (uint32_t)(SRC >> 32));
		CHECK(w[s + 4] == ((4864u >> 6) << 9));
		// 24.8 window: XMIN 0, XMAX 1199, YMIN 0, YMAX 1999 in bits 8..24 (a 1:1 copy for BLIT_OP_SCALE).
		CHECK(w[win] == 0u && w[win + 1] == (1199u << 8) && w[win + 2] == 0u && w[win + 3] == (1999u << 8));
		CHECK(w[r] == 0u && w[r + 1] == (1199u | (1999u << 16)));
		CHECK(w[d] == (48u | (1u << 10)));
		CHECK(w[d + 1] == (uint32_t)(k ? BACK : SCANOUT) && w[d + 2] == (uint32_t)((k ? BACK : SCANOUT) >> 32));
		CHECK(w[d + 3] == (k ? 4864u : 4800u) >> 6);
		CHECK(w[b] == ((0xfu << 20) | (48u << 8)) && w[g] == w[b]);
		CHECK(w[o] == ((0xfu << 12) | (48u << 3)));
		CHECK(w[f] == 0u && w[f + 1] == 0u && w[f + 2] == 0u);
	}
	// The A610 magic once, the sysmem CCU before each copy, and UCHE invalidated first.
	CHECK(reg_at(w, n, 0x9804u, 0) > 0 && reg_at(w, n, 0x9804u, 1) < 0);
	CHECK(reg_at(w, n, GTA4L_PRESENT_RB_CCU_CNTL, 1) > 0 && w[reg_at(w, n, GTA4L_PRESENT_RB_CCU_CNTL, 1)] == 0x01000001u);
	CHECK(w[0] == gta4l_pm4_type7(GTA4L_CP_EVENT_WRITE, 1u) && w[1] == 0x31u);
	CHECK(w[n - 1] == gta4l_pm4_type7(GTA4L_CP_WAIT_FOR_IDLE, 0u));
	// Encoders agree with Gta4lGpuHw.c for every register and opcode width the job uses.
	for (uint32_t reg = 0; reg < 0x10000u; reg += 7u)
		for (uint32_t count = 1; count < 8u; ++count) CHECK(gta4l_present_pkt4(reg, count) == gta4l_pm4_type4(reg, count));
	for (uint32_t op = 0; op < 128u; ++op)
		for (uint32_t count = 0; count < 6u; ++count) CHECK(gta4l_present_pkt7(op, count) == gta4l_pm4_type7(op, count));

	// Scanout only (no copy-back surface): one copy, 84 words.
	n = build(w, GTA4L_PRESENT_IB_MAX_WORDS, scan, 0, back, TS);
	CHECK(n == 84u && walk(w, n, &blits, &events, &wfis) && blits == 1u);
	CHECK(!memcmp(w, golden, 83u * sizeof(uint32_t)));

	// Limits accepted: smallest pitch, largest coordinates, both pitch fields at their maximum.
	const struct gta4l_present_copy edge = {0x40u, 0xffffffff0000ull, 0x7fffu * 64u, 0xffffu * 64u, 16384u, 1u, 0u};
	CHECK(build(w, GTA4L_PRESENT_IB_MAX_WORDS, edge, 0, back, TS) == 84u);
	const struct gta4l_present_copy tiny = {0x40u, 0x80u, 64u, 64u, 16u, 16384u, 0u};
	CHECK(build(w, GTA4L_PRESENT_IB_MAX_WORDS, tiny, 0, back, TS) == 84u);

	// Wide texels (gta4l-fb-wide): the same job length, 16- and 8-byte integer formats, the width in texels.
	for (uint32_t wide = 1u; wide <= 2u; ++wide) {
		struct gta4l_present_copy ws = scan, wb = back;
		ws.wide = wb.wide = wide;
		memset(w, 0xa5, sizeof w);
		CHECK(build(w, GTA4L_PRESENT_IB_MAX_WORDS, ws, 1, wb, TS) == 141u);
		const uint32_t fmt = wide == 1u ? 104u : 131u, texels = 1200u >> wide;
		unsigned found = 0;
		for (uint32_t i = 0; i + 5u < 141u; ++i) {
			if (w[i] == gta4l_present_pkt4(GTA4L_PRESENT_TPL1_A2D_SRC_TEXTURE_INFO, 5u)) {
				CHECK(w[i + 1] == (fmt | 0x00500000u));
				CHECK(w[i + 2] == (texels | (2000u << 15)));
				++found;
			}
			if (w[i] == gta4l_present_pkt4(GTA4L_PRESENT_RB_A2D_BLT_CNTL, 1u)) CHECK(w[i + 1] == ((fmt << 8) | 0x07f00000u));
			if (w[i] == gta4l_present_pkt4(GTA4L_PRESENT_SP_A2D_OUTPUT_INFO, 1u)) CHECK(w[i + 1] == (4u | (fmt << 3) | 0xf000u));
			if (w[i] == gta4l_present_pkt4(GTA4L_PRESENT_RB_A2D_DEST_BUFFER_INFO, 4u)) CHECK(w[i + 1] == fmt);
			if (w[i] == gta4l_present_pkt4(GTA4L_PRESENT_GRAS_A2D_DEST_TL, 2u)) CHECK((w[i + 2] & 0x3fffu) == texels - 1u);
		}
		CHECK(found == 2u);
	}

	// Refusals: nothing to submit.
	struct gta4l_present_copy bad;
	bad = scan; bad.wide = 3u; CHECK(!build(w, GTA4L_PRESENT_IB_MAX_WORDS, bad, 0, back, TS));
	bad = scan; bad.wide = 2u; bad.width = 1198u; CHECK(!build(w, GTA4L_PRESENT_IB_MAX_WORDS, bad, 0, back, TS));
	bad = scan; bad.wide = 1u; bad.width = 1199u; CHECK(!build(w, GTA4L_PRESENT_IB_MAX_WORDS, bad, 0, back, TS));
	bad = scan; bad.src += 16u; CHECK(!build(w, GTA4L_PRESENT_IB_MAX_WORDS, bad, 0, back, TS));
	bad = scan; bad.dst += 32u; CHECK(!build(w, GTA4L_PRESENT_IB_MAX_WORDS, bad, 0, back, TS));
	bad = scan; bad.src = 0; CHECK(!build(w, GTA4L_PRESENT_IB_MAX_WORDS, bad, 0, back, TS));
	bad = scan; bad.src_pitch = 4800u + 4u; CHECK(!build(w, GTA4L_PRESENT_IB_MAX_WORDS, bad, 0, back, TS));
	bad = scan; bad.dst_pitch = 4736u; CHECK(!build(w, GTA4L_PRESENT_IB_MAX_WORDS, bad, 0, back, TS));
	bad = scan; bad.src_pitch = 0x8000u * 64u; CHECK(!build(w, GTA4L_PRESENT_IB_MAX_WORDS, bad, 0, back, TS));
	bad = scan; bad.dst_pitch = 0x10000u * 64u; CHECK(!build(w, GTA4L_PRESENT_IB_MAX_WORDS, bad, 0, back, TS));
	bad = scan; bad.width = 0; CHECK(!build(w, GTA4L_PRESENT_IB_MAX_WORDS, bad, 0, back, TS));
	bad = scan; bad.height = 0; CHECK(!build(w, GTA4L_PRESENT_IB_MAX_WORDS, bad, 0, back, TS));
	bad = scan; bad.width = 16385u; bad.src_pitch = bad.dst_pitch = 0x10040u;
	CHECK(!build(w, GTA4L_PRESENT_IB_MAX_WORDS, bad, 0, back, TS));
	bad = scan; bad.height = 16385u; CHECK(!build(w, GTA4L_PRESENT_IB_MAX_WORDS, bad, 0, back, TS));
	bad = scan; bad.dst = 0xffffffffffffff00ull; CHECK(!build(w, GTA4L_PRESENT_IB_MAX_WORDS, bad, 0, back, TS));
	bad = back; bad.dst += 64u * 3u + 1u; CHECK(!build(w, GTA4L_PRESENT_IB_MAX_WORDS, scan, 1, bad, TS));
	CHECK(!build(w, GTA4L_PRESENT_IB_MAX_WORDS, scan, 1, back, 0));
	CHECK(!build(w, GTA4L_PRESENT_IB_MAX_WORDS, scan, 1, back, TS + 4u));
	CHECK(!gta4l_present_ib(w, GTA4L_PRESENT_IB_MAX_WORDS, &scan, 0u, TS));
	CHECK(!gta4l_present_ib(w, GTA4L_PRESENT_IB_MAX_WORDS, &scan, 3u, TS));
	CHECK(!gta4l_present_ib(NULL, GTA4L_PRESENT_IB_MAX_WORDS, &scan, 1u, TS));
	CHECK(!gta4l_present_ib(w, GTA4L_PRESENT_IB_MAX_WORDS, NULL, 1u, TS));
	// A buffer one word short is refused without a store past it.
	memset(w, 0xa5, sizeof w);
	CHECK(!build(w, 140u, scan, 1, back, TS));
	CHECK(w[140] == 0xa5a5a5a5u);
	CHECK(build(w, 141u, scan, 1, back, TS) == 141u);

	// Scan stamps (gta4l-fb-scan-trace): CP_REG_TO_MEM of the 64-bit always-on counter after the first setup's WFI (copy start),
	// after a WFI behind the scanout copy (copy end) and after the final WFI (job end); otherwise the job is unchanged.
	{
		const struct gta4l_present_copy both[2] = {scan, back};
		const struct gta4l_present_opts plain = {TS, 0u, 1u, 0}, stamped = {TS, STAMPS, 1u, 0};
		memset(w, 0xa5, sizeof w);
		CHECK(gta4l_present_job(w, GTA4L_PRESENT_IB_MAX_WORDS, both, 2u, &plain) == 141u && !memcmp(w, golden, sizeof golden));
		memset(w, 0xa5, sizeof w);
		n = gta4l_present_job(w, GTA4L_PRESENT_IB_MAX_WORDS, both, 2u, &stamped);
		CHECK(n == 154u && n <= GTA4L_PRESENT_IB_MAX_WORDS && w[154] == 0xa5a5a5a5u);
		CHECK(walk(w, n, &blits, &events, &wfis) && blits == 2u && events == 1u + 2u * 4u + 2u && wfis == 4u);
		const int s0 = op_at(w, n, GTA4L_PRESENT_CP_REG_TO_MEM, 0), s1 = op_at(w, n, GTA4L_PRESENT_CP_REG_TO_MEM, 1);
		const int s2 = op_at(w, n, GTA4L_PRESENT_CP_REG_TO_MEM, 2), b0 = op_at(w, n, GTA4L_PRESENT_CP_BLIT, 0);
		const int b1 = op_at(w, n, GTA4L_PRESENT_CP_BLIT, 1), wfi0 = op_at(w, n, GTA4L_PRESENT_CP_WAIT_FOR_IDLE, 0);
		CHECK(s0 > 0 && s1 > 0 && s2 > 0 && op_at(w, n, GTA4L_PRESENT_CP_REG_TO_MEM, 3) < 0);
		if (s0 > 0 && s1 > 0 && s2 > 0) {
			const int at[3] = {s0, s1, s2};
			for (unsigned k = 0; k < 3; ++k) {
				CHECK(w[at[k]] == gta4l_pm4_type7(GTA4L_PRESENT_CP_REG_TO_MEM, 3u));
				CHECK(w[at[k] + 1] == (0x0980u | (2u << 18) | (1u << 30)));
				CHECK(w[at[k] + 2] == (uint32_t)(STAMPS + 8u * k) && w[at[k] + 3] == (uint32_t)((STAMPS + 8u * k) >> 32));
			}
			CHECK(wfi0 < s0 && s0 < b0 && b0 < s1 && s1 < b1);
			CHECK(w[s1 - 1] == gta4l_pm4_type7(GTA4L_PRESENT_CP_WAIT_FOR_IDLE, 0u));
			CHECK(w[s2 - 1] == gta4l_pm4_type7(GTA4L_PRESENT_CP_WAIT_FOR_IDLE, 0u) && (uint32_t)s2 + 4u == n);
		}
		// Scanout only: 84 + 13 words; one word short is refused without a store past it.
		CHECK(gta4l_present_job(w, GTA4L_PRESENT_IB_MAX_WORDS, both, 1u, &stamped) == 97u);
		memset(w, 0xa5, sizeof w);
		CHECK(!gta4l_present_job(w, 153u, both, 2u, &stamped) && w[153] == 0xa5a5a5a5u);

		// Async copy-back (flipBackSubmit): 1-copy stamped job at BACK_STAMPS (0xf60), both full-frame and damage-cut.
		{
			const struct gta4l_present_opts back_stamped = {TS, BACK_STAMPS, 1u, 0};
			struct gta4l_present_copy cut_back;
			CHECK(gta4l_present_copy_rect(&back, 37u, 200u, 300u, 400u, &cut_back));
			const struct gta4l_present_copy cases[2] = {back, cut_back};
			for (unsigned c = 0; c < 2u; ++c) {
				memset(w, 0xa5, sizeof w);
				n = gta4l_present_job(w, GTA4L_PRESENT_IB_MAX_WORDS, &cases[c], 1u, &back_stamped);
				CHECK(n == 97u && n <= GTA4L_PRESENT_IB_MAX_WORDS && w[97] == 0xa5a5a5a5u);
				CHECK(walk(w, n, &blits, &events, &wfis) && blits == 1u && events == 1u + 4u + 1u && wfis == 3u);
				const int bs0 = op_at(w, n, GTA4L_PRESENT_CP_REG_TO_MEM, 0);
				const int bs1 = op_at(w, n, GTA4L_PRESENT_CP_REG_TO_MEM, 1);
				const int bs2 = op_at(w, n, GTA4L_PRESENT_CP_REG_TO_MEM, 2);
				const int bb0 = op_at(w, n, GTA4L_PRESENT_CP_BLIT, 0);
				const int bwfi0 = op_at(w, n, GTA4L_PRESENT_CP_WAIT_FOR_IDLE, 0);
				CHECK(bs0 > 0 && bs1 > 0 && bs2 > 0 && op_at(w, n, GTA4L_PRESENT_CP_REG_TO_MEM, 3) < 0);
				if (bs0 > 0 && bs1 > 0 && bs2 > 0) {
					const int bat[3] = {bs0, bs1, bs2};
					for (unsigned k = 0; k < 3u; ++k) {
						CHECK(w[bat[k]] == gta4l_pm4_type7(GTA4L_PRESENT_CP_REG_TO_MEM, 3u));
						CHECK(w[bat[k] + 1] == (0x0980u | (2u << 18) | (1u << 30)));
						CHECK(w[bat[k] + 2] == (uint32_t)(BACK_STAMPS + 8u * k));
						CHECK(w[bat[k] + 3] == (uint32_t)((BACK_STAMPS + 8u * k) >> 32));
					}
					CHECK(bwfi0 < bs0 && bs0 < bb0 && bb0 < bs1 && bs1 < bs2);
					CHECK(w[bs1 - 1] == gta4l_pm4_type7(GTA4L_PRESENT_CP_WAIT_FOR_IDLE, 0u));
					CHECK(w[bs2 - 1] == gta4l_pm4_type7(GTA4L_PRESENT_CP_WAIT_FOR_IDLE, 0u) && (uint32_t)bs2 + 4u == n);
				}
			}
			memset(w, 0xa5, sizeof w);
			CHECK(!gta4l_present_job(w, 96u, &back, 1u, &back_stamped) && w[96] == 0xa5a5a5a5u);
		}
		const struct gta4l_present_opts odd = {TS, STAMPS + 4u, 1u, 0}, wrap = {TS, UINT64_MAX - 16u, 1u, 0};
		const struct gta4l_present_opts nots = {0u, STAMPS, 1u, 0};
		CHECK(!gta4l_present_job(w, GTA4L_PRESENT_IB_MAX_WORDS, both, 2u, &odd));
		CHECK(!gta4l_present_job(w, GTA4L_PRESENT_IB_MAX_WORDS, both, 2u, &wrap));
		CHECK(!gta4l_present_job(w, GTA4L_PRESENT_IB_MAX_WORDS, both, 2u, &nots));
		CHECK(!gta4l_present_job(w, GTA4L_PRESENT_IB_MAX_WORDS, both, 2u, NULL));
	}

	// The scan model. The write order is a permutation of the active lines for any band count and order.
	{
		static const uint32_t rows_set[4] = {1u, 7u, 2000u, 2001u}, strip_set[5] = {1u, 2u, 3u, 32u, 0u};
		static unsigned char hit[2001];
		for (unsigned a = 0; a < 4; ++a)
			for (unsigned b = 0; b < 5; ++b)
				for (unsigned f = 0; f < 4; ++f) {
					const uint32_t rows = rows_set[a], strips = strip_set[b] ? strip_set[b] : rows;
					if (strips > rows) continue;
					const struct gta4l_present_scan m = {rows, rows + 116u, 7876u, 0u, (int)(f & 1u), strips, (int)(f >> 1)};
					CHECK(gta4l_present_scan_ok(&m));
					memset(hit, 0, sizeof hit);
					unsigned dup = 0;
					for (uint32_t j = 0; j < rows; ++j) {
						const uint32_t i = gta4l_present_scan_index(&m, j);
						if (i >= rows || hit[i]) ++dup;
						else hit[i] = 1;
					}
					CHECK(!dup);
				}
	}
	// The panel: 2000 active rows in 2116 lines of 7876 ns; a 5.5 ms scanout copy (gpu69: two copies in about 11 ms).
	{
		const uint64_t line = 7876u, copy = 5500000u;
		uint32_t at = 0;
		struct gta4l_present_scan m = {2000u, 2116u, 7876u, 0u, 0, 1u, 0};
		// Unflipped, one band: clean from about row 1301 (1999 - 2000 x 2750 / 7876) to the end of the blanking; earlier, the
		// copy overtakes the scan in refresh n at about 1.54 x the start row.
		CHECK(!gta4l_present_scan_tear(&m, 1340u * line, copy, &at) && at == 2000u);
		CHECK(!gta4l_present_scan_tear(&m, 1302u * line, copy, &at));
		CHECK(gta4l_present_scan_tear(&m, 1299u * line, copy, &at) == 1u);
		CHECK(!gta4l_present_scan_tear(&m, 2115u * line, copy, &at));
		CHECK(gta4l_present_scan_tear(&m, 1200u * line, copy, &at) == 1u && at >= 1838u && at <= 1850u);
		CHECK(gta4l_present_scan_tear(&m, 0u, copy, &at) == 1u && at == 1u);
		// Flipped (the pipe fetches bottom to top), one band written top to bottom: torn wherever it starts.
		m.flip_ud = 1;
		unsigned clean = 0;
		for (uint32_t start = 0; start < 2116u; ++start) clean += !gta4l_present_scan_tear(&m, start * line, copy, &at);
		CHECK(clean == 0u);
		CHECK(gta4l_present_scan_tear(&m, 1340u * line, copy, &at) && at > 0u && at < 2000u);
		// Flipped with 32 bands from the bottom up: clean again from about row 1322 to row 2099.
		m.strips = 32u;
		m.bottom_up = 1;
		CHECK(!gta4l_present_scan_tear(&m, 1340u * line, copy, &at));
		CHECK(!gta4l_present_scan_tear(&m, 2090u * line, copy, &at));
		CHECK(gta4l_present_scan_tear(&m, 1000u * line, copy, &at) == 1u);
		CHECK(gta4l_present_scan_tear(&m, 2110u * line, copy, &at) == 2u && at < 47u);
		// Refusals: a start past the refresh, an empty geometry, more bands than rows.
		CHECK(!gta4l_present_scan_tear(&m, 2116u * line, copy, &at) && at == 2000u);
		m.strips = 2001u;
		CHECK(!gta4l_present_scan_ok(&m) && !gta4l_present_scan_tear(&m, 0u, copy, &at));
		m.strips = 32u;
		m.total = 2000u;
		CHECK(!gta4l_present_scan_ok(&m));
		CHECK(!gta4l_present_scan_tear(NULL, 0u, copy, NULL));
	}

	// Bands (gta4l-fb-vsync): the scanout copy as 16 bands from the bottom up, each later band only its window, rectangle,
	// CP_BLIT and CCU flush; the copy-back stays one copy; strips 0 and 1 are the unbanded job.
	{
		const struct gta4l_present_copy both[2] = {scan, back};
		const struct gta4l_present_opts one = {TS, 0u, 0u, 1}, banded = {TS, STAMPS, 16u, 1}, down = {TS, 0u, 16u, 0};
		memset(w, 0xa5, sizeof w);
		CHECK(gta4l_present_job(w, GTA4L_PRESENT_IB_MAX_WORDS, both, 2u, &one) == 141u && !memcmp(w, golden, sizeof golden));
		memset(w, 0xa5, sizeof w);
		n = gta4l_present_job(w, GTA4L_PRESENT_IB_MAX_WORDS, both, 2u, &banded);
		CHECK(n == 154u + 15u * 15u && n <= GTA4L_PRESENT_IB_MAX_WORDS && w[n] == 0xa5a5a5a5u);
		CHECK(GTA4L_PRESENT_IB_MAX_WORDS * 4u <= 4096u);
		CHECK(walk(w, n, &blits, &events, &wfis) && blits == 17u && events == 1u + 2u * 4u + 17u && wfis == 4u);
		// Band k (from 0) covers rows 2000 - 125 (k + 1) .. 2000 - 125 k - 1, source window and destination alike.
		static unsigned char row_hit[2000];
		memset(row_hit, 0, sizeof row_hit);
		unsigned bad_band = 0;
		for (unsigned k = 0; k < 16u; ++k) {
			const int win = reg_at(w, n, GTA4L_PRESENT_GRAS_A2D_SRC_XMIN, k), r = reg_at(w, n, GTA4L_PRESENT_GRAS_A2D_DEST_TL, k);
			if (win < 0 || r < 0) {
				++bad_band;
				continue;
			}
			const uint32_t y0 = 2000u - 125u * (k + 1u), y1 = y0 + 124u;
			if (w[win] != 0u || w[win + 1] != (1199u << 8) || w[win + 2] != (y0 << 8) || w[win + 3] != (y1 << 8)) ++bad_band;
			if (w[r] != (y0 << 16) || w[r + 1] != (1199u | (y1 << 16))) ++bad_band;
			for (uint32_t y = (w[r] >> 16); y <= (w[r + 1] >> 16) && y < 2000u; ++y) row_hit[y]++;
		}
		CHECK(!bad_band);
		unsigned once = 0;
		for (unsigned y = 0; y < 2000u; ++y) once += row_hit[y] == 1u;
		CHECK(once == 2000u);
		// The 17th window is the copy-back's whole frame; the source, destination and 2D state are written once per copy.
		const int cb = reg_at(w, n, GTA4L_PRESENT_GRAS_A2D_SRC_XMIN, 16);
		CHECK(cb > 0 && w[cb + 2] == 0u && w[cb + 3] == (1999u << 8));
		CHECK(reg_at(w, n, GTA4L_PRESENT_TPL1_A2D_SRC_TEXTURE_INFO, 1) > cb - 8);
		CHECK(reg_at(w, n, GTA4L_PRESENT_TPL1_A2D_SRC_TEXTURE_INFO, 2) < 0);
		CHECK(reg_at(w, n, GTA4L_PRESENT_RB_A2D_DEST_BUFFER_INFO, 2) < 0);
		// The stamps still bracket the whole banded scanout copy.
		const int s0 = op_at(w, n, GTA4L_PRESENT_CP_REG_TO_MEM, 0), s1 = op_at(w, n, GTA4L_PRESENT_CP_REG_TO_MEM, 1);
		CHECK(s0 > 0 && s0 < op_at(w, n, GTA4L_PRESENT_CP_BLIT, 0) && s1 > op_at(w, n, GTA4L_PRESENT_CP_BLIT, 15) &&
		      s1 < op_at(w, n, GTA4L_PRESENT_CP_BLIT, 16));
		// Top down: band k is rows 125 k ..; a short last band when the height does not divide.
		n = gta4l_present_job(w, GTA4L_PRESENT_IB_MAX_WORDS, both, 1u, &down);
		CHECK(n == 84u + 15u * 15u && walk(w, n, &blits, &events, &wfis) && blits == 16u);
		const int r0 = reg_at(w, n, GTA4L_PRESENT_GRAS_A2D_DEST_TL, 0), r15 = reg_at(w, n, GTA4L_PRESENT_GRAS_A2D_DEST_TL, 15);
		CHECK(r0 > 0 && w[r0] == 0u && w[r0 + 1] == (1199u | (124u << 16)));
		CHECK(r15 > 0 && w[r15] == (1875u << 16) && w[r15 + 1] == (1199u | (1999u << 16)));
		const struct gta4l_present_copy odd_rows = {SRC, SCANOUT, 4864u, 4800u, 1200u, 1001u, 0u};
		const struct gta4l_present_opts three = {TS, 0u, 3u, 1};
		n = gta4l_present_job(w, GTA4L_PRESENT_IB_MAX_WORDS, &odd_rows, 1u, &three);
		const int q0 = reg_at(w, n, GTA4L_PRESENT_GRAS_A2D_DEST_TL, 0), q2 = reg_at(w, n, GTA4L_PRESENT_GRAS_A2D_DEST_TL, 2);
		CHECK(n == 84u + 2u * 15u && q0 > 0 && q2 > 0);
		if (q0 > 0 && q2 > 0) CHECK(w[q0] == (668u << 16) && w[q0 + 1] == (1199u | (1000u << 16)) && w[q2] == 0u);
		// Refusals: more bands than allowed or than rows; one word short is refused without a store past it.
		const struct gta4l_present_opts many = {TS, 0u, GTA4L_PRESENT_MAX_STRIPS + 1u, 1}, all = {TS, 0u, 16u, 1};
		const struct gta4l_present_copy short_rows = {SRC, SCANOUT, 4864u, 4800u, 1200u, 15u, 0u};
		CHECK(!gta4l_present_job(w, GTA4L_PRESENT_IB_MAX_WORDS, both, 2u, &many));
		CHECK(!gta4l_present_job(w, GTA4L_PRESENT_IB_MAX_WORDS, &short_rows, 1u, &all));
		memset(w, 0xa5, sizeof w);
		CHECK(!gta4l_present_job(w, 154u + 15u * 15u - 1u, both, 2u, &banded) && w[154u + 15u * 15u - 1u] == 0xa5a5a5a5u);
	}
	// The start window (gta4l_present_scan_window) against the tear model: every start inside is clean for the fastest and the
	// slowest copy and for no and the full fetch lead; one line outside on either side tears for one of them.
	{
		const uint64_t line = 7876u;
		static const struct {uint32_t strips; int flip; uint64_t cmin, cmax;} cases[6] = {
			{16u, 1, 5400000u, 5600000u}, {16u, 1, 3800000u, 4200000u}, {8u, 1, 5500000u, 5500000u},
			{1u, 0, 5400000u, 5600000u}, {16u, 0, 2500000u, 7000000u}, {16u, 1, 2500000u, 7000000u}};
		for (unsigned k = 0; k < 6u; ++k) {
			const struct gta4l_present_scan m = {2000u, 2116u, 7876u, 24u, cases[k].flip, cases[k].strips, cases[k].flip};
			struct gta4l_present_scan m0 = m;
			m0.lead = 0u;
			int64_t lo = -1, hi = -1;
			CHECK(gta4l_present_scan_window(&m, cases[k].cmin, cases[k].cmax, &lo, &hi));
			CHECK(lo >= 0 && lo < hi && hi < (int64_t)(2116u * line));
			if (lo < 0 || hi <= lo) continue;
			unsigned torn_inside = 0;
			for (int64_t t = lo; t <= hi; t += (int64_t)line / 4)
				for (unsigned e = 0; e < 4u; ++e) {
					const uint64_t copy = e & 1u ? cases[k].cmax : cases[k].cmin;
					torn_inside += gta4l_present_scan_tear(e & 2u ? &m : &m0, (uint64_t)t, copy, NULL) != 0u;
				}
			CHECK(torn_inside == 0u);
			unsigned torn_lo = 0, torn_hi = 0;
			for (unsigned e = 0; e < 4u; ++e) {
				const uint64_t copy = e & 1u ? cases[k].cmax : cases[k].cmin;
				torn_lo += gta4l_present_scan_tear(e & 2u ? &m : &m0, (uint64_t)(lo - (int64_t)line), copy, NULL) != 0u;
				torn_hi += gta4l_present_scan_tear(e & 2u ? &m : &m0, (uint64_t)(hi + (int64_t)line), copy, NULL) != 0u;
			}
			CHECK(torn_lo > 0u && torn_hi > 0u);
		}
		// The numbers the kernel uses at 320 MHz (copy 5.4..5.6 ms), flipped pipe, 16 bands from the bottom up: the copy may start
		// from about active row 1358 to about row 2047 (the blanking), a 5.4 ms window; one top-down copy has none at all.
		const struct gta4l_present_scan fl = {2000u, 2116u, 7876u, 24u, 1, 16u, 1}, one_band = {2000u, 2116u, 7876u, 24u, 1, 1u, 0};
		int64_t lo = 0, hi = 0;
		CHECK(gta4l_present_scan_window(&fl, 5400000u, 5600000u, &lo, &hi));
		CHECK(lo / (int64_t)line >= 1350 && lo / (int64_t)line <= 1365 && hi / (int64_t)line >= 2040 && hi / (int64_t)line <= 2055);
		CHECK(!gta4l_present_scan_window(&one_band, 5400000u, 5600000u, &lo, &hi));
		// Refusals: copy times out of order or over a second, a bad model, no outputs.
		CHECK(!gta4l_present_scan_window(&fl, 5600000u, 5400000u, &lo, &hi));
		CHECK(!gta4l_present_scan_window(&fl, 5400000u, 2000000000u, &lo, &hi));
		CHECK(!gta4l_present_scan_window(NULL, 5400000u, 5600000u, &lo, &hi));
		CHECK(!gta4l_present_scan_window(&fl, 5400000u, 5600000u, NULL, &hi));
	}

	// gta4l-fb-damage: the copy-back cut to the dirty rectangle, widened to 16-pixel columns, clipped, and refused back to the
	// whole copy when there is nothing to cut.
	{
		const struct gta4l_present_copy full = {SRC, BACK, 4864u, 4864u, 1200u, 2000u, 0u};
		struct gta4l_present_copy cut;
		CHECK(gta4l_present_copy_rect(&full, 37u, 1500u, 100u, 40u, &cut));
		CHECK(cut.src == SRC + 1500ull * 4864u + 32u * 4u && cut.dst == BACK + 1500ull * 4864u + 32u * 4u);
		CHECK(cut.width == 112u && cut.height == 40u && cut.src_pitch == 4864u && cut.dst_pitch == 4864u);
		CHECK(gta4l_present_copy_ok(&cut) && !(cut.src & 63u) && !(cut.dst & 63u));
		// The right edge: past the frame is clipped to it, the last column group is the frame's own width.
		CHECK(gta4l_present_copy_rect(&full, 1190u, 1990u, 500u, 500u, &cut));
		CHECK(cut.width == 1200u - 1184u && cut.height == 10u && cut.src == SRC + 1990ull * 4864u + 1184u * 4u);
		// Whole frame in, whole frame out.
		CHECK(gta4l_present_copy_rect(&full, 0u, 0u, 1200u, 2000u, &cut) && !memcmp(&cut, &full, sizeof cut));
		// Wide copies keep whole texels (16-byte texels: 4 pixels).
		const struct gta4l_present_copy wide = {SRC, BACK, 4864u, 4864u, 1200u, 2000u, 2u};
		CHECK(gta4l_present_copy_rect(&wide, 5u, 7u, 3u, 1u, &cut) && cut.width == 16u && cut.height == 1u && cut.wide == 2u);
		uint32_t w2[GTA4L_PRESENT_IB_MAX_WORDS];
		const struct gta4l_present_copy pair[2] = {{SRC, SCANOUT, 4864u, 4800u, 1200u, 2000u, 0u}, cut};
		CHECK(gta4l_present_ib(w2, GTA4L_PRESENT_IB_MAX_WORDS, pair, 2u, TS) == 141u);
		// Nothing to cut: empty, outside the frame, an invalid copy, no output.
		CHECK(!gta4l_present_copy_rect(&full, 10u, 10u, 0u, 5u, &cut) && !memcmp(&cut, &full, sizeof cut));
		CHECK(!gta4l_present_copy_rect(&full, 10u, 10u, 5u, 0u, &cut));
		CHECK(!gta4l_present_copy_rect(&full, 1200u, 0u, 5u, 5u, &cut) && !memcmp(&cut, &full, sizeof cut));
		CHECK(!gta4l_present_copy_rect(&full, 0u, 2000u, 5u, 5u, &cut));
		CHECK(!gta4l_present_copy_rect(&full, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, &cut));
		CHECK(gta4l_present_copy_rect(&full, 0u, 1999u, 0xffffffffu, 0xffffffffu, &cut) && cut.width == 1200u && cut.height == 1u);
		struct gta4l_present_copy odd = full;
		odd.src = SRC + 4u;
		CHECK(!gta4l_present_copy_rect(&odd, 0u, 0u, 16u, 16u, &cut) && !memcmp(&cut, &odd, sizeof cut));
		CHECK(!gta4l_present_copy_rect(&full, 0u, 0u, 16u, 16u, NULL));
		CHECK(!gta4l_present_copy_rect(NULL, 0u, 0u, 16u, 16u, &cut));
		// The display widens its rectangle to the same 16-pixel columns before it hands it over and before its damage check
		// (build-gta4l-legacy-display-22H390.py damageRects), so the check's excluded rectangle and the copy's are the same
		// pixels: the widened rectangle cuts to exactly itself, for every left edge and width of a 1200-pixel row.
		for (uint32_t left = 0; left < 1200u; left += 3u) {
			for (uint32_t span = 1; left + span <= 1200u; span += 7u) {
				const uint32_t x1 = left + span, right = x1 > ((1200u - 1u) & ~15u) ? 1200u : (x1 + 15u) & ~15u;
				const uint32_t rx = left & ~15u, rw = right - rx;
				const int ok = gta4l_present_copy_rect(&full, rx, 100u, rw, 50u, &cut);
				if (!ok || cut.src != SRC + 100ull * 4864u + rx * 4ull || cut.width != rw || cut.height != 50u ||
				    rx > left || rx + rw < left + span) {
					CHECK(0);
					left = 1200u;
					break;
				}
			}
		}
		CHECK(1);
	}

	if (failures) {
		printf("FAIL gta4l gpu present (%u of %u checks)\n", failures, checks);
		return 1;
	}
	printf("PASS gta4l gpu present (%u checks)\n", checks);
	return 0;
}
