/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * gta4l DSI6G panel-brightness backend.
 *
 * gta4l_dsi_set_brightness() is the proven DCS 0x51 command-DMA path: it
 * preserves and restores the DSI control/DMA/trigger/clock registers, writes
 * one 39 51 <dbv hi> <dbv lo> packet, and returns whether the command
 * completed. The test mode calls it for 0x03ff, holds 3 s, then restores
 * 0x07ff and panics with the command state. The backlight service calls it
 * for the OS slider.
 */
#include <sys/types.h>
#include <pexpert/pexpert.h>
#include <machine/machine_routines.h>
#include <kern/debug.h>

#include "Gta4lHandoffAudit.h"

void gta4l_dsi_brightness_run(void);
extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern void IODelay(unsigned int microseconds);
extern void IOSleep(unsigned int milliseconds);
extern void FlushPoC_DcacheRegion(vm_offset_t, size_t);

volatile uint32_t gta4l_dsi_bright_state[8];
static uintptr_t gta4l_dsi_base;
static uintptr_t gta4l_dsi_packet;
static int gta4l_dsi_open_done;

static inline uint32_t
gta4l_dsi_read32(uintptr_t base, uint32_t offset)
{
	return *(volatile uint32_t *)(base + offset);
}

static inline void
gta4l_dsi_write32(uintptr_t base, uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)(base + offset) = value;
}

static int
gta4l_dsi_open(void)
{
	if (gta4l_dsi_open_done) {
		return gta4l_dsi_base != 0 && gta4l_dsi_packet != 0;
	}
	gta4l_dsi_open_done = 1;
	gta4l_dsi_base = ml_io_map(GTA4L_DSI0_BASE, GTA4L_DSI0_SIZE);
	gta4l_dsi_packet = ml_io_map(GTA4L_DSI_PACKET_PHYS,
	    GTA4L_DSI_PACKET_SIZE);
	return gta4l_dsi_base != 0 && gta4l_dsi_packet != 0;
}

static uint32_t
gta4l_dsi_packet_word1(uint32_t dbv)
{
	return 0xff000000u | ((dbv & 0xffu) << 16) |
	    (((dbv >> 8) & 0xffu) << 8) | 0x51u;
}

static void
gta4l_dsi_packet_write(uintptr_t packet, uint32_t dbv)
{
	uint32_t *words = (uint32_t *)packet;

	words[0] = 0xc0390003u; /* WC=3, DCS long write, last, long */
	words[1] = gta4l_dsi_packet_word1(dbv);
	words[2] = 0xffffffffu;
	words[3] = 0xffffffffu;
	FlushPoC_DcacheRegion((vm_offset_t)packet, GTA4L_DSI_PACKET_SIZE);
	__asm__ volatile("dsb sy" ::: "memory");
}

int
gta4l_dsi_set_brightness(uint32_t dbv)
{
	uintptr_t dsi;
	uintptr_t packet;
	uint32_t saved_ctrl;
	uint32_t saved_dma;
	uint32_t saved_cfg0;
	uint32_t saved_cfg1;
	uint32_t saved_trig;
	uint32_t saved_intr;
	uint32_t saved_clk;
	uint32_t intr;
	uint32_t status = 0;
	uint32_t trig;
	uint32_t i;
	int done = 0;

	if (!gta4l_dsi_open()) {
		gta4l_dsi_bright_state[0] = 0;
		return 0;
	}
	dsi = gta4l_dsi_base;
	packet = gta4l_dsi_packet;

	saved_ctrl = gta4l_dsi_read32(dsi, GTA4L_DSI_CTRL);
	saved_dma = gta4l_dsi_read32(dsi, GTA4L_DSI_CMD_DMA_CTRL);
	saved_cfg0 = gta4l_dsi_read32(dsi, GTA4L_DSI_CMD_CFG0);
	saved_cfg1 = gta4l_dsi_read32(dsi, GTA4L_DSI_CMD_CFG1);
	saved_trig = gta4l_dsi_read32(dsi, GTA4L_DSI_TRIG_CTRL);
	saved_intr = gta4l_dsi_read32(dsi, GTA4L_DSI_INTR_CTRL);
	saved_clk = gta4l_dsi_read32(dsi, GTA4L_DSI_CLK_CTRL);

	trig = (saved_trig & ~0x1fffu) | 0x00001004u;

	gta4l_dsi_write32(dsi, GTA4L_DSI_CTRL,
	    saved_ctrl | 0x00000001u | 0x00000004u);
	gta4l_dsi_write32(dsi, GTA4L_DSI_CMD_DMA_CTRL,
	    saved_dma | (1u << 26));
	gta4l_dsi_write32(dsi, GTA4L_DSI_CMD_CFG0, 8u);
	gta4l_dsi_write32(dsi, GTA4L_DSI_CMD_CFG1,
	    0x2cu | (0x3cu << 8) | (1u << 16));
	gta4l_dsi_write32(dsi, GTA4L_DSI_TRIG_CTRL, trig);
	gta4l_dsi_write32(dsi, GTA4L_DSI_INTR_CTRL,
	    saved_intr | GTA4L_DSI_CMD_MASK_DONE);

	gta4l_dsi_packet_write(packet, dbv);
	intr = gta4l_dsi_read32(dsi, GTA4L_DSI_INTR_CTRL);
	gta4l_dsi_write32(dsi, GTA4L_DSI_INTR_CTRL,
	    intr | GTA4L_DSI_CMD_DONE);
	gta4l_dsi_write32(dsi, GTA4L_DSI_DMA_BASE, GTA4L_DSI_PACKET_PHYS);
	gta4l_dsi_write32(dsi, GTA4L_DSI_DMA_LEN, 8u);
	gta4l_dsi_write32(dsi, GTA4L_DSI_TRIG_DMA, 1u);
	__asm__ volatile("dsb sy" ::: "memory");

	for (i = 0; i < 2000u; i++) {
		status = gta4l_dsi_read32(dsi, GTA4L_DSI_INTR_CTRL);
		if (status & GTA4L_DSI_CMD_DONE) {
			done = 1;
			break;
		}
		IODelay(100);
	}

	gta4l_dsi_bright_state[0] = (uint32_t)done;
	gta4l_dsi_bright_state[1] = status;
	gta4l_dsi_bright_state[2] = gta4l_dsi_read32(dsi, GTA4L_DSI_STATUS0);
	gta4l_dsi_bright_state[3] = gta4l_dsi_read32(dsi,
	    GTA4L_DSI_ERR_INT_MASK0);
	gta4l_dsi_bright_state[4] = saved_ctrl;
	gta4l_dsi_bright_state[5] = saved_dma;
	gta4l_dsi_bright_state[6] = saved_trig;
	gta4l_dsi_bright_state[7] = saved_clk;

	gta4l_dsi_write32(dsi, GTA4L_DSI_CTRL, saved_ctrl);
	gta4l_dsi_write32(dsi, GTA4L_DSI_CMD_DMA_CTRL, saved_dma);
	gta4l_dsi_write32(dsi, GTA4L_DSI_CMD_CFG0, saved_cfg0);
	gta4l_dsi_write32(dsi, GTA4L_DSI_CMD_CFG1, saved_cfg1);
	gta4l_dsi_write32(dsi, GTA4L_DSI_TRIG_CTRL, saved_trig);
	gta4l_dsi_write32(dsi, GTA4L_DSI_INTR_CTRL, saved_intr);
	gta4l_dsi_write32(dsi, GTA4L_DSI_CLK_CTRL, saved_clk);
	__asm__ volatile("dsb sy" ::: "memory");
	return done;
}

void
gta4l_dsi_brightness_run(void)
{
	int a;
	int b;

	a = gta4l_dsi_set_brightness(GTA4L_DSI_BRIGHT_TEST);
	if (a) {
		IOSleep(3000);
	}
	b = gta4l_dsi_set_brightness(GTA4L_DSI_BRIGHT_BOOT);
	panic("GTA4L-DSI BRIGHT done=%d/%d intr=%08x stat=%08x "
	    "err=%08x ctrl=%08x dma=%08x trig=%08x clk=%08x",
	    a, b, gta4l_dsi_bright_state[1], gta4l_dsi_bright_state[2],
	    gta4l_dsi_bright_state[3], gta4l_dsi_bright_state[4],
	    gta4l_dsi_bright_state[5], gta4l_dsi_bright_state[6],
	    gta4l_dsi_bright_state[7]);
}
