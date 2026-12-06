/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * gta4l reversible DSI6G brightness probe.
 *
 * The clean dump showed DSI0 is a DSI6G controller with command mode enabled.
 * This probe builds a DCS long write 0x51 packet in the unused tail of the
 * display-reserved region, sends DBV 0x03ff, sends the boot level 0x07ff
 * again, and panics with the command-DMA status. It never resets the panel or
 * touches the rails, and it restores 0x07ff on the way out.
 */
#include <sys/types.h>
#include <pexpert/pexpert.h>
#include <machine/machine_routines.h>
#include <kern/debug.h>

#include "Gta4lHandoffAudit.h"

void gta4l_dsi_brightness_run(void);
extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern void IODelay(unsigned int microseconds);
extern void FlushPoC_DcacheRegion(vm_offset_t, size_t);
extern void IOSleep(unsigned int milliseconds);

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

static uint32_t
gta4l_dsi_packet_word1(uint32_t dbv)
{
	return 0xff000000u | ((dbv & 0xffu) << 16) |
	    (((dbv >> 8) & 0xffu) << 8) | 0x51u;
}

static void
gta4l_dsi_packet(uintptr_t packet, uint32_t dbv)
{
	uint32_t *words = (uint32_t *)packet;

	words[0] = 0xc0390003u; /* WC=3, DCS long write, last, long */
	words[1] = gta4l_dsi_packet_word1(dbv);
	words[2] = 0xffffffffu;
	words[3] = 0xffffffffu;
	FlushPoC_DcacheRegion((vm_offset_t)packet, GTA4L_DSI_PACKET_SIZE);
	__asm__ volatile("dsb sy" ::: "memory");
}

static uint32_t
gta4l_dsi_trigger(uintptr_t dsi, uintptr_t packet, uint32_t dbv)
{
	uint32_t status = 0;
	uint32_t i;

	gta4l_dsi_packet(packet, dbv);
	/* Clear the previous completion bit, then trigger. */
	status = gta4l_dsi_read32(dsi, GTA4L_DSI_INTR_CTRL);
	gta4l_dsi_write32(dsi, GTA4L_DSI_INTR_CTRL,
	    status | GTA4L_DSI_CMD_DONE);
	gta4l_dsi_write32(dsi, GTA4L_DSI_DMA_BASE, GTA4L_DSI_PACKET_PHYS);
	gta4l_dsi_write32(dsi, GTA4L_DSI_DMA_LEN, 8u);
	gta4l_dsi_write32(dsi, GTA4L_DSI_TRIG_DMA, 1u);
	__asm__ volatile("dsb sy" ::: "memory");

	for (i = 0; i < 2000u; i++) {
		status = gta4l_dsi_read32(dsi, GTA4L_DSI_INTR_CTRL);
		if (status & GTA4L_DSI_CMD_DONE) {
			return 1;
		}
		IODelay(100);
	}
	return 0;
}

void
gta4l_dsi_brightness_run(void)
{
	uintptr_t dsi = ml_io_map(GTA4L_DSI0_BASE, GTA4L_DSI0_SIZE);
	uintptr_t packet = ml_io_map(GTA4L_DSI_PACKET_PHYS,
	    GTA4L_DSI_PACKET_SIZE);
	uint32_t saved_ctrl;
	uint32_t saved_dma;
	uint32_t saved_cfg0;
	uint32_t saved_cfg1;
	uint32_t saved_trig;
	uint32_t saved_intr;
	uint32_t saved_clk;
	uint32_t done_test;
	uint32_t done_boot;
	uint32_t intr;
	uint32_t status;
	uint32_t err;
	uint32_t trig;

	if (dsi == 0 || packet == 0) {
		panic("GTA4L-DSI BRIGHT REFUSED map=%u%u",
		    dsi != 0, packet != 0);
	}

	saved_ctrl = gta4l_dsi_read32(dsi, GTA4L_DSI_CTRL);
	saved_dma = gta4l_dsi_read32(dsi, GTA4L_DSI_CMD_DMA_CTRL);
	saved_cfg0 = gta4l_dsi_read32(dsi, GTA4L_DSI_CMD_CFG0);
	saved_cfg1 = gta4l_dsi_read32(dsi, GTA4L_DSI_CMD_CFG1);
	saved_trig = gta4l_dsi_read32(dsi, GTA4L_DSI_TRIG_CTRL);
	saved_intr = gta4l_dsi_read32(dsi, GTA4L_DSI_INTR_CTRL);
	saved_clk = gta4l_dsi_read32(dsi, GTA4L_DSI_CLK_CTRL);

	/* Preserve the high trigger bits, but request a software trigger that
	 * waits for the video blanking window. */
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

	done_test = gta4l_dsi_trigger(dsi, packet, GTA4L_DSI_BRIGHT_TEST);
	if (done_test) {
		IOSleep(3000);
	}
	done_boot = gta4l_dsi_trigger(dsi, packet, GTA4L_DSI_BRIGHT_BOOT);

	intr = gta4l_dsi_read32(dsi, GTA4L_DSI_INTR_CTRL);
	status = gta4l_dsi_read32(dsi, GTA4L_DSI_STATUS0);
	err = gta4l_dsi_read32(dsi, GTA4L_DSI_ERR_INT_MASK0);

	gta4l_dsi_write32(dsi, GTA4L_DSI_CTRL, saved_ctrl);
	gta4l_dsi_write32(dsi, GTA4L_DSI_CMD_DMA_CTRL, saved_dma);
	gta4l_dsi_write32(dsi, GTA4L_DSI_CMD_CFG0, saved_cfg0);
	gta4l_dsi_write32(dsi, GTA4L_DSI_CMD_CFG1, saved_cfg1);
	gta4l_dsi_write32(dsi, GTA4L_DSI_TRIG_CTRL, saved_trig);
	gta4l_dsi_write32(dsi, GTA4L_DSI_INTR_CTRL, saved_intr);
	gta4l_dsi_write32(dsi, GTA4L_DSI_CLK_CTRL, saved_clk);
	__asm__ volatile("dsb sy" ::: "memory");

	panic("GTA4L-DSI BRIGHT done=%u/%u intr=%08x stat=%08x "
	    "err=%08x ctrl=%08x dma=%08x cfg=%08x/%08x trig=%08x clk=%08x",
	    done_test, done_boot, intr, status, err, saved_ctrl, saved_dma,
	    saved_cfg0, saved_cfg1, saved_trig, saved_clk);
}
