/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test for package/Gta4lGpuZoom.h: opt-in 70/67/60% geometry, QSEED3 golden values and full register restore. */
#include <stdio.h>
#include <string.h>
#include "Gta4lGpuZoom.h"

static unsigned checks, failures;
#define CHECK(cond) do { ++checks; if (!(cond)) { ++failures; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); } } while (0)

int main(void)
{
	uint32_t w = 0, h = 0;
	CHECK(gta4l_zoom_canvas(0, 1200, 2000, &w, &h) && w == 1200 && h == 2000);
	CHECK(gta4l_zoom_canvas(100, 1200, 2000, &w, &h) && w == 1200 && h == 2000);
	CHECK(gta4l_zoom_canvas(70, 1200, 2000, &w, &h) && w == 840 && h == 1400);
	CHECK(gta4l_zoom_canvas(67, 1200, 2000, &w, &h) && w == 804 && h == 1340);
	CHECK(gta4l_zoom_canvas(60, 1200, 2000, &w, &h) && w == 720 && h == 1200);
	CHECK(!gta4l_zoom_canvas(70, 1080, 1920, &w, &h));
	CHECK(!gta4l_zoom_canvas(67, 1080, 1920, &w, &h));
	CHECK(!gta4l_zoom_canvas(60, 1080, 1920, &w, &h));
	CHECK(!gta4l_zoom_canvas(68, 1200, 2000, &w, &h));
	CHECK(!gta4l_zoom_canvas(75, 1200, 2000, &w, &h));
	CHECK(!gta4l_zoom_canvas(50, 1200, 2000, &w, &h));
	CHECK(!gta4l_zoom_canvas(70, 0, 2000, &w, &h));
	CHECK(!gta4l_zoom_canvas(70, 1200, 2000, NULL, &h));
	CHECK(!gta4l_zoom_canvas(70, 1200, 2000, &w, NULL));
	CHECK(gta4l_zoom_stride(840) == 3456u);
	CHECK(gta4l_zoom_stride(804) == 3328u);
	CHECK(gta4l_zoom_stride(720) == 2944u);
	CHECK(gta4l_zoom_stride(1200) == 4864u); /* Generic 128-byte alignment; native panels use their 64-byte pitch. */
	CHECK(gta4l_zoom_stride(840) % 128u == 0u);
	CHECK(gta4l_zoom_stride(804) % 128u == 0u);
	CHECK(gta4l_zoom_stride(720) % 128u == 0u);
	CHECK(gta4l_zoom_scale_supported(1200, 2000, 1200, 2000));
	CHECK(gta4l_zoom_scale_supported(840, 1400, 1200, 2000));
	CHECK(gta4l_zoom_scale_supported(804, 1340, 1200, 2000));
	CHECK(gta4l_zoom_scale_supported(720, 1200, 1200, 2000));
	CHECK(!gta4l_zoom_scale_supported(1200, 2000, 840, 1400));
	CHECK(!gta4l_zoom_scale_supported(801, 1335, 1200, 2000));
	CHECK(!gta4l_zoom_scale_supported(900, 1500, 1200, 2000));
	CHECK(!gta4l_zoom_scale_supported(0, 1400, 1200, 2000));
	CHECK(!gta4l_zoom_scale_supported(840, 1400, 1200, 16385));
	CHECK(gta4l_zoom_phase_step(840, 1200) == 1468006u);
	CHECK(gta4l_zoom_phase_step(1400, 2000) == 1468006u);
	CHECK(gta4l_zoom_phase_step(804, 1200) == 0x1570a3u);
	CHECK(gta4l_zoom_phase_step(1340, 2000) == 0x1570a3u);
	CHECK(gta4l_zoom_phase_step(720, 1200) == 0x133333u);
	CHECK(gta4l_zoom_phase_step(1200, 2000) == 0x133333u);
	CHECK(gta4l_zoom_phase_step(1200, 1200) == (1u << 21));
	CHECK(gta4l_zoom_phase_step(0, 1200) == 0u);
	CHECK(gta4l_zoom_op_mode(true) == 0xa0024501u);
	CHECK(gta4l_zoom_op_mode(false) == 0x80024101u);
	const uint32_t *lut = gta4l_zoom_lut_words();
	CHECK(lut != NULL);
	CHECK(lut[0] == 0x00000000u && lut[16] == 0xeede3afau && lut[32] == 0xf09090f0u);
	for (unsigned i = 0; i < GTA4L_ZOOM_LUT_WORDS; ++i)
		CHECK((((lut[i] >> 24) & 0xffu) + ((lut[i] >> 16) & 0xffu) + ((lut[i] >> 8) & 0xffu) +
		       (lut[i] & 0xffu)) % 256u == 0u);

	struct Gta4lVigZoomReg regs[GTA4L_ZOOM_REG_COUNT];
	CHECK(gta4l_vig_zoom_build(840, 1400, 1200, 2000, true, regs) == GTA4L_ZOOM_REG_COUNT);
	const uint16_t offs[GTA4L_ZOOM_REG_COUNT] = {
		0x000, 0x008, 0x00c, 0x010, 0xa04, 0xa10, 0xa14, 0xa18, 0xa1c, 0xa20,
		0xa40, 0xa44, 0xa48, 0xa90, 0xa94, 0xa98, 0xa9c,
		0x100, 0x104, 0x108, 0x110, 0x114, 0x118, 0x120, 0x124, 0x128,
		0xa24, 0xa28, 0xa2c, 0xa30, 0xa34, 0xa38, 0xa3c, 0xa60,
	};
	const uint32_t vals[GTA4L_ZOOM_REG_COUNT] = {
		0x05780348u, 0u, 0x07d004b0u, 0u, 0xa0024501u, 0x00166666u, 0x00166666u, 0x00166666u,
		0x00166666u, 0x02040204u, 0x05780348u, 0x05780348u, 0x07d004b0u,
		0u, 0u, 0u, 0u, 0u, 0u, 0x05780348u, 0u, 0u, 0x05780348u, 0u, 0u, 0x05780348u,
		0x00060006u, 0x00f48600u, 0x03ff0000u, 0x02000028u,
		0x3f800066u, 0x02004000u, 0x3fe00000u, 0x00000020u,

	};
	for (unsigned i = 0; i < GTA4L_ZOOM_REG_COUNT; ++i) {
		CHECK(regs[i].off == offs[i]);
		CHECK(regs[i].val == vals[i]);
	}
	for (unsigned i = 0; i < GTA4L_ZOOM_REG_COUNT; ++i)
		for (unsigned j = i + 1; j < GTA4L_ZOOM_REG_COUNT; ++j)
			CHECK(regs[i].off != regs[j].off);
	/* Source format/op-mode (flip LR/UD, format) and QSEED coefficient LUT control stay untouched. */
	for (unsigned i = 0; i < GTA4L_ZOOM_REG_COUNT; ++i) {
		CHECK(regs[i].off != 0x030u && regs[i].off != 0x038u && regs[i].off != 0xa4cu);
	}
	/* Equal horizontal/vertical phase steps for the 3:5 panel aspect. */
	CHECK(regs[5].val == regs[6].val && regs[7].val == regs[8].val);
	struct Gta4lVigZoomReg regs67[GTA4L_ZOOM_REG_COUNT];
	CHECK(gta4l_vig_zoom_build(804, 1340, 1200, 2000, true, regs67) == GTA4L_ZOOM_REG_COUNT);
	const uint32_t vals67[GTA4L_ZOOM_REG_COUNT] = {
		0x053c0324u, 0u, 0x07d004b0u, 0u, 0xa0024501u, 0x001570a3u, 0x001570a3u, 0x001570a3u,
		0x001570a3u, 0x02040204u, 0x053c0324u, 0x053c0324u, 0x07d004b0u,
		0u, 0u, 0u, 0u, 0u, 0u, 0x053c0324u, 0u, 0u, 0x053c0324u, 0u, 0u, 0x053c0324u,
		0x00060006u, 0x00f48600u, 0x03ff0000u, 0x02000028u,
		0x3f800066u, 0x02004000u, 0x3fe00000u, 0x00000020u,

	};
	for (unsigned i = 0; i < GTA4L_ZOOM_REG_COUNT; ++i) {
		CHECK(regs67[i].off == offs[i]);
		CHECK(regs67[i].val == vals67[i]);
	}
	struct Gta4lVigZoomReg regs60[GTA4L_ZOOM_REG_COUNT];
	CHECK(gta4l_vig_zoom_build(720, 1200, 1200, 2000, true, regs60) == GTA4L_ZOOM_REG_COUNT);
	const uint32_t vals60[GTA4L_ZOOM_REG_COUNT] = {
		0x04b002d0u, 0u, 0x07d004b0u, 0u, 0xa0024501u, 0x00133333u, 0x00133333u, 0x00133333u,
		0x00133333u, 0x02040204u, 0x04b002d0u, 0x04b002d0u, 0x07d004b0u,
		0u, 0u, 0u, 0u, 0u, 0u, 0x04b002d0u, 0u, 0u, 0x04b002d0u, 0u, 0u, 0x04b002d0u,
		0x00060006u, 0x00f48600u, 0x03ff0000u, 0x02000028u,
		0x3f800066u, 0x02004000u, 0x3fe00000u, 0x00000020u,

	};
	for (unsigned i = 0; i < GTA4L_ZOOM_REG_COUNT; ++i) {
		CHECK(regs60[i].off == offs[i]);
		CHECK(regs60[i].val == vals60[i]);
	}

	/* Simulate a save -> program -> restore transition on an arbitrary original register file (GOP native defaults). */
	uint32_t bank[0x1000];
	for (unsigned i = 0; i < 0x1000; ++i) bank[i] = 0x10000000u + i * 0x101u;
	bank[0x30] = 0x000237ffu;
	bank[0x38] = 0x80006000u;
	uint32_t original[0x1000], saved[GTA4L_ZOOM_REG_COUNT];
	memcpy(original, bank, sizeof bank);
	for (unsigned i = 0; i < GTA4L_ZOOM_REG_COUNT; ++i) saved[i] = bank[regs[i].off];
	for (unsigned i = 0; i < GTA4L_ZOOM_REG_COUNT; ++i) bank[regs[i].off] = regs[i].val;
	CHECK(bank[0x000] == 0x05780348u && bank[0x00c] == 0x07d004b0u && bank[0xa04] == 0xa0024501u);
	CHECK(bank[0xa24] == 0x00060006u && bank[0xa60] == 0x00000020u && bank[0xb00] == original[0xb00]);
	CHECK(bank[0x030] == 0x000237ffu && bank[0x038] == 0x80006000u && bank[0xa4c] == original[0xa4c]); /* flip/format/LUT preserved */
	for (unsigned i = 0; i < GTA4L_ZOOM_REG_COUNT; ++i) bank[regs[i].off] = saved[i];
	CHECK(memcmp(bank, original, sizeof bank) == 0);
	/* Non-zoom builds still describe native registers but the kernel path skips writes for native output. */
	struct Gta4lVigZoomReg native[GTA4L_ZOOM_REG_COUNT];
	gta4l_vig_zoom_build(1200, 2000, 1200, 2000, true, native);
	CHECK(native[0].val == 0x07d004b0u && native[5].val == (1u << 21) && native[9].val == 0x02040204u);
	struct Gta4lVigZoomReg alpha0[GTA4L_ZOOM_REG_COUNT];
	gta4l_vig_zoom_build(840, 1400, 1200, 2000, false, alpha0);
	CHECK(alpha0[4].val == 0x80024101u);
	printf("PASS gta4l display zoom (%u checks)\n", checks);
	return failures ? 1 : 0;
}
