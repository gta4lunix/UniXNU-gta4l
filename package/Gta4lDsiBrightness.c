/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * gta4l DSI6G panel command backend.
 *
 * gta4l_dsi_set_brightness() sends the proven DCS 0x51 long write.
 * gta4l_dsi_send_short() sends a DCS short write with no parameters, used for
 * panel sleep/wake (0x28/0x10 and 0x11/0x29). Both preserve and restore the
 * DSI control/DMA/trigger/clock registers and return whether the command
 * completed. The test mode holds 0x03ff for 3 s, restores 0x07ff and panics
 * with the command state; the backlight service uses the same backend.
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
volatile uint32_t gta4l_panel_power_state[7];
static uintptr_t gta4l_dsi_base;
static uintptr_t gta4l_dsi_packet;
static int gta4l_dsi_open_done;
static int gta4l_panel_asleep;
static uint32_t gta4l_panel_last_brightness = GTA4L_DSI_BRIGHT_BOOT;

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
gta4l_dsi_bright_word1(uint32_t dbv)
{
	return 0xff000000u | ((dbv & 0xffu) << 16) |
	    (((dbv >> 8) & 0xffu) << 8) | 0x51u;
}

/*
 * shortcut: no lock serializes the DCS sender with the sleep/wake sequence.
 * The backlight service and the selector-12 hook are expected to arrive in
 * order; if a wake races a brightness request, one command can overwrite the
 * shared packet buffer. Add an IOLock around gta4l_dsi_send, and hold it
 * across the whole sleep/wake sequence, if that is ever observed.
 */
static int
gta4l_dsi_send(uint32_t word0, uint32_t word1, uint32_t len)
{
	uintptr_t dsi;
	uintptr_t packet;
	uint32_t *words;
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
	words = (uint32_t *)packet;
	words[0] = word0;
	words[1] = word1;
	words[2] = 0xffffffffu;
	words[3] = 0xffffffffu;
	FlushPoC_DcacheRegion((vm_offset_t)packet, GTA4L_DSI_PACKET_SIZE);
	__asm__ volatile("dsb sy" ::: "memory");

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

	intr = gta4l_dsi_read32(dsi, GTA4L_DSI_INTR_CTRL);
	gta4l_dsi_write32(dsi, GTA4L_DSI_INTR_CTRL,
	    intr | GTA4L_DSI_CMD_DONE);
	gta4l_dsi_write32(dsi, GTA4L_DSI_DMA_BASE, GTA4L_DSI_PACKET_PHYS);
	gta4l_dsi_write32(dsi, GTA4L_DSI_DMA_LEN, len);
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

int
gta4l_dsi_set_brightness(uint32_t dbv)
{
	int done = gta4l_dsi_send(0xc0390003u,
	    gta4l_dsi_bright_word1(dbv), 8u);

	if (done && dbv) {
		gta4l_panel_last_brightness = dbv;
	}
	return done;
}

int
gta4l_dsi_send_short(uint8_t command)
{
	uint32_t word0 = (uint32_t)command | (0x05u << 16) | (0x80u << 24);

	return gta4l_dsi_send(word0, 0xffffffffu, 4u);
}

int
gta4l_dsi_panel_is_asleep(void)
{
	return gta4l_panel_asleep;
}

int
gta4l_dsi_panel_sleep(void)
{
	int off;
	int sleep;

	gta4l_panel_power_state[0] = gta4l_panel_power_state[0] + 1;
	gta4l_panel_power_state[2] = 0;
	if (gta4l_panel_asleep) {
		gta4l_panel_power_state[3] = 1;
		return 1;
	}
	off = gta4l_dsi_send_short(GTA4L_DSI_PANEL_OFF);
	IOSleep(GTA4L_DSI_OFF_WAIT_MS);
	sleep = gta4l_dsi_send_short(GTA4L_DSI_SLEEP_IN);
	IOSleep(GTA4L_DSI_SLEEP_WAIT_MS);
	if (off && sleep) {
		gta4l_panel_asleep = 1;
		gta4l_panel_power_state[5] = gta4l_panel_power_state[5] + 1;
	}
	gta4l_panel_power_state[3] = (uint32_t)(off && sleep);
	return off && sleep;
}

int
gta4l_dsi_panel_wake(void)
{
	int out;
	int on;
	int restore = 1;

	gta4l_panel_power_state[1] = gta4l_panel_power_state[1] + 1;
	gta4l_panel_power_state[2] = 1;
	if (!gta4l_panel_asleep) {
		gta4l_panel_power_state[4] = 1;
		return 1;
	}
	out = gta4l_dsi_send_short(GTA4L_DSI_SLEEP_OUT);
	IOSleep(GTA4L_DSI_WAKE_WAIT_MS);
	on = gta4l_dsi_send_short(GTA4L_DSI_DISPLAY_ON);
	IOSleep(GTA4L_DSI_ON_WAIT_MS);
	if (out && on) {
		gta4l_panel_asleep = 0;
		gta4l_panel_power_state[5] = gta4l_panel_power_state[5] + 1;
		if (gta4l_panel_last_brightness) {
			restore = gta4l_dsi_set_brightness(
			    gta4l_panel_last_brightness);
		}
	}
	gta4l_panel_power_state[4] = (uint32_t)(out && on);
	gta4l_panel_power_state[6] = (uint32_t)restore;
	return out && on && restore;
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
