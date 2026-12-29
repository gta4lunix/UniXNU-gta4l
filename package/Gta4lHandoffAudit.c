/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * gta4l read-only handoff audit and PM6125 button poll.
 *
 * Two modes share one SPMI observer reader:
 *
 *   - gta4l-handoff-audit=1: the one-shot diagnostic from
 *     docs/buttons-audit.md and docs/brightness-audit.md. It snapshots the
 *     DSI/MDSS/clock registers, polls the key statuses for 20 s, and panics
 *     with the result.
 *   - gta4l-buttons-hid=1: a debounced poll thread that starts only after
 *     NativeHidInput installs its report-2 sink. It calls the sink with the
 *     HID mask on every press/release and never writes a PMIC register.
 *
 * The only MMIO store in this file is the SPMI observer command word. Every
 * PMIC access is a read transaction; every DSI, PHY, MDSS and clock access is
 * a load. The diagnostic mode is called from bsd_init; the HID mode starts
 * from the HID device's start path.
 */
#include <sys/types.h>
#include <pexpert/pexpert.h>
#include <machine/machine_routines.h>
#include <kern/debug.h>
#include <kern/thread.h>

#include "Gta4lHandoffAudit.h"

void gta4l_handoff_audit_run(void);
extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern void IODelay(unsigned int microseconds);
extern void IOSleep(unsigned int milliseconds);
extern void thread_terminate(thread_t thread);
extern void thread_soft_bind_cluster_type(thread_t thread, char cluster_type) __attribute__((weak));

static int gta4l_handoff_audit_ran;
static uint16_t gta4l_apid_map[4096];

struct gta4l_spmi {
	uintptr_t core;
	uintptr_t obs;
	uint32_t version;
	uint32_t count;
	uint32_t map_offset;
	uint32_t apid_stride;
};

static struct gta4l_spmi gta4l_spmi_ctx;
static int gta4l_spmi_ready;
static int gta4l_buttons_launched;
static gta4l_buttons_callback gta4l_buttons_callback_fn;
static int gta4l_buttons_last_pon;
static int gta4l_buttons_last_gpio;
static int gta4l_buttons_log;
volatile uint32_t gta4l_buttons_state[4];

static inline uint32_t
gta4l_read32(uintptr_t base, uint32_t offset)
{
	return *(volatile uint32_t *)(base + offset);
}

static inline void
gta4l_write32(uintptr_t base, uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)(base + offset) = value;
}

static int
gta4l_spmi_init(struct gta4l_spmi *spmi)
{
	uint32_t apid;
	uint32_t i;

	spmi->version = gta4l_read32(spmi->core, GTA4L_SPMI_VERSION);
	if (spmi->version >= 0x50000000u && spmi->version < 0x70000000u) {
		spmi->map_offset = GTA4L_SPMI_APID_MAP_V5;
		spmi->apid_stride = 0x80u;
	} else if (spmi->version >= 0x70000000u &&
	    spmi->version < 0x80000000u) {
		spmi->map_offset = GTA4L_SPMI_APID_MAP_V7;
		spmi->apid_stride = 0x20u;
	} else {
		return 0;
	}
	spmi->count = gta4l_read32(spmi->core, GTA4L_SPMI_FEATURES) & 0x7ffu;
	if (spmi->count > GTA4L_SPMI_APID_MAX) {
		spmi->count = GTA4L_SPMI_APID_MAX;
	}
	for (i = 0; i < 4096u; i++) {
		gta4l_apid_map[i] = GTA4L_SPMI_APID_INVALID;
	}
	for (apid = 0; apid < spmi->count; apid++) {
		uint32_t value = gta4l_read32(spmi->core,
		    spmi->map_offset + GTA4L_SPMI_APID_MAP_STRIDE * apid);
		uint32_t ppid;
		if (value == 0u) {
			continue;
		}
		ppid = (value >> 8) & 0xfffu;
		if (gta4l_apid_map[ppid] == GTA4L_SPMI_APID_INVALID) {
			gta4l_apid_map[ppid] = (uint16_t)apid;
		}
	}
	return 1;
}

static int
gta4l_spmi_read8(uint16_t address)
{
	uint16_t ppid = (uint16_t)((address >> 8) & 0xffu);
	uint16_t apid = gta4l_apid_map[ppid];
	uintptr_t channel;
	uint32_t command;
	uint32_t status = 0;
	uint32_t i;

	if (!gta4l_spmi_ready || apid == GTA4L_SPMI_APID_INVALID) {
		return -1;
	}
	channel = gta4l_spmi_ctx.obs + gta4l_spmi_ctx.apid_stride * apid;
	command = (GTA4L_SPMI_CMD_READ << 27) |
	    ((uint32_t)(address & 0xffu) << 4);
	/* The only store in this file: the observer read command word. */
	gta4l_write32(channel, GTA4L_SPMI_OBS_CMD, command);
	__asm__ volatile("dsb sy" ::: "memory");
	for (i = 0; i < GTA4L_SPMI_POLL_LIMIT; i++) {
		status = gta4l_read32(channel, GTA4L_SPMI_OBS_STATUS);
		if (status & GTA4L_SPMI_STATUS_DONE) {
			break;
		}
		IODelay(1);
	}
	if ((status & GTA4L_SPMI_STATUS_DONE) == 0u) {
		return -2;
	}
	if (status & (GTA4L_SPMI_STATUS_FAIL | GTA4L_SPMI_STATUS_DENIED |
	    GTA4L_SPMI_STATUS_DROPPED)) {
		return -3;
	}
	__asm__ volatile("dmb sy" ::: "memory");
	return (int)(gta4l_read32(channel, GTA4L_SPMI_OBS_RDATA0) & 0xffu);
}

static int
gta4l_spmi_open(void)
{
	uintptr_t core;
	uintptr_t obs;

	if (gta4l_spmi_ready) {
		return 1;
	}
	core = ml_io_map(GTA4L_SPMI_CORE_BASE, GTA4L_SPMI_CORE_SIZE);
	obs = ml_io_map(GTA4L_SPMI_OBS_BASE, GTA4L_SPMI_OBS_SIZE);
	if (core == 0 || obs == 0) {
		return 0;
	}
	gta4l_spmi_ctx.core = (uintptr_t)core;
	gta4l_spmi_ctx.obs = (uintptr_t)obs;
	gta4l_spmi_ctx.version = 0;
	gta4l_spmi_ctx.count = 0;
	gta4l_spmi_ctx.map_offset = 0;
	gta4l_spmi_ctx.apid_stride = 0;
	gta4l_spmi_ready = gta4l_spmi_init(&gta4l_spmi_ctx);
	return gta4l_spmi_ready;
}

int
gta4l_buttons_logging(void)
{
	return gta4l_buttons_log;
}

static uint32_t
gta4l_buttons_sample(void)
{
	int pon = gta4l_spmi_read8(GTA4L_PM6125_PON_STATUS);
	int gpio = gta4l_spmi_read8(GTA4L_PM6125_GPIO5_STATUS);
	uint32_t pressed = 0;

	gta4l_buttons_last_pon = pon;
	gta4l_buttons_last_gpio = gpio;
	if (pon < 0 || gpio < 0) {
		return GTA4L_BUTTONS_ERROR;
	}
	if (pon & 0x01) {
		pressed |= GTA4L_BUTTONS_POWER;
	}
	if (pon & 0x02) {
		pressed |= GTA4L_BUTTONS_VOLDOWN;
	}
	if ((gpio & 0x01) == 0) {
		pressed |= GTA4L_BUTTONS_VOLUP;
	}
	return pressed;
}

static uint32_t
gta4l_buttons_hid_mask(uint32_t pressed)
{
	uint32_t mask = 0;

	if (pressed & GTA4L_BUTTONS_POWER) {
		mask |= GTA4L_BUTTONS_HID_POWER;
	}
	if (pressed & GTA4L_BUTTONS_VOLUP) {
		mask |= GTA4L_BUTTONS_HID_VOLUP;
	}
	if (pressed & GTA4L_BUTTONS_VOLDOWN) {
		mask |= GTA4L_BUTTONS_HID_VOLDOWN;
	}
	return mask;
}

static void
gta4l_buttons_thread(void *parameter, wait_result_t result)
{
	uint32_t candidate = 0;
	uint32_t stable = 0;
	uint32_t last = 0;
	uint32_t polls = 0;

	(void)parameter;
	(void)result;
	if (&thread_soft_bind_cluster_type) {
		thread_soft_bind_cluster_type(current_thread(), 'E');
	}
	if (!gta4l_spmi_open()) {
		gta4l_buttons_state[1] = 1;
		if (gta4l_buttons_log) {
			kprintf("GTA4L-BTN spmi-open-fail\n");
		}
		thread_terminate(current_thread());
	}
	gta4l_buttons_state[0] = 1;
	if (gta4l_buttons_log) {
		kprintf("GTA4L-BTN start ver=%x apids=%u pon=%u gpio=%u\n",
		    (unsigned)gta4l_spmi_ctx.version, (unsigned)gta4l_spmi_ctx.count,
		    (unsigned)gta4l_apid_map[0x08], (unsigned)gta4l_apid_map[0xc4]);
	}
	for (;;) {
		uint32_t sample = gta4l_buttons_sample();
		polls++;
		if (sample == GTA4L_BUTTONS_ERROR) {
			gta4l_buttons_state[1] = gta4l_buttons_state[1] + 1;
			if (gta4l_buttons_log && (gta4l_buttons_state[1] == 1u ||
			    (gta4l_buttons_state[1] % 250u) == 0u)) {
				kprintf("GTA4L-BTN read-error n=%u pon=%d gpio=%d\n",
				    (unsigned)gta4l_buttons_state[1],
				    gta4l_buttons_last_pon,
				    gta4l_buttons_last_gpio);
			}
			IOSleep(GTA4L_BUTTONS_POLL_MS);
			continue;
		}
		if (sample == candidate) {
			if (stable < 2u) {
				stable++;
			}
		} else {
			candidate = sample;
			stable = 1;
		}
		if (stable >= 2u && candidate != last) {
			uint32_t mask = gta4l_buttons_hid_mask(candidate);
			last = candidate;
			gta4l_buttons_state[2] = mask;
			gta4l_buttons_state[3] = gta4l_buttons_state[3] + 1;
			if (gta4l_buttons_log) {
				kprintf("GTA4L-BTN state=%x hid=%x n=%u pon=%d gpio=%d\n",
				    (unsigned)candidate, (unsigned)mask,
				    (unsigned)gta4l_buttons_state[3],
				    gta4l_buttons_last_pon,
				    gta4l_buttons_last_gpio);
			}
			if (gta4l_buttons_callback_fn != 0) {
				gta4l_buttons_callback_fn(mask);
			}
		}
		if (gta4l_buttons_log && (polls % 500u) == 0u) {
			kprintf("GTA4L-BTN poll n=%u last=%u state=%x errors=%u\n",
			    (unsigned)polls, (unsigned)last,
			    (unsigned)gta4l_buttons_state[2],
			    (unsigned)gta4l_buttons_state[1]);
		}
		IOSleep(GTA4L_BUTTONS_POLL_MS);
	}
}

int
gta4l_buttons_start(gta4l_buttons_callback callback)
{
	int enabled = 1;
	int log = 0;
	thread_t thread;

	(void)PE_parse_boot_argn(GTA4L_BUTTONS_LOG_ARG, &log, sizeof(log));
	gta4l_buttons_log = (log != 0);
	if (PE_parse_boot_argn(GTA4L_BUTTONS_HID_ARG, &enabled,
	    sizeof(enabled)) && enabled == 0) {
		if (gta4l_buttons_log) {
			kprintf("GTA4L-BTN disabled\n");
		}
		return 0;
	}
	if (gta4l_buttons_launched) {
		gta4l_buttons_callback_fn = callback;
		if (gta4l_buttons_log) {
			kprintf("GTA4L-BTN start-already\n");
		}
		return 1;
	}
	gta4l_buttons_callback_fn = callback;
	gta4l_buttons_launched = 1;
	if (kernel_thread_start(gta4l_buttons_thread, 0, &thread) !=
	    KERN_SUCCESS) {
		gta4l_buttons_state[1] = 1;
		if (gta4l_buttons_log) {
			kprintf("GTA4L-BTN start-thread-fail\n");
		}
		return 0;
	}
	thread_deallocate(thread);
	if (gta4l_buttons_log) {
		kprintf("GTA4L-BTN start-ok\n");
	}
	return 1;
}

static void
gta4l_dsi_dump_run(void)
{
	uintptr_t dsi0 = ml_io_map(GTA4L_DSI0_BASE, GTA4L_DSI0_SIZE);
	uintptr_t dsi1 = ml_io_map(GTA4L_DSI1_BASE, GTA4L_DSI1_SIZE);
	uintptr_t phy = ml_io_map(GTA4L_DSI_PHY_BASE, GTA4L_DSI_PHY_SIZE);
	uintptr_t mdss = ml_io_map(GTA4L_MDSS_BASE, GTA4L_MDSS_SIZE);
	uintptr_t cc = ml_io_map(GTA4L_DISP_CC_BASE, GTA4L_DISP_CC_SIZE);
	uint32_t d0[8] = {0};
	uint32_t d1[8] = {0};
	uint32_t p[4] = {0};
	uint32_t m[4] = {0};
	uint32_t c[4] = {0};
	uint32_t i;

	if (dsi0 != 0) {
		for (i = 0; i < 8u; i++) {
			d0[i] = gta4l_read32((uintptr_t)dsi0, i * 4u);
		}
	}
	if (dsi1 != 0) {
		for (i = 0; i < 8u; i++) {
			d1[i] = gta4l_read32((uintptr_t)dsi1, i * 4u);
		}
	}
	if (phy != 0) {
		for (i = 0; i < 4u; i++) {
			p[i] = gta4l_read32((uintptr_t)phy, i * 4u);
		}
	}
	if (mdss != 0) {
		for (i = 0; i < 4u; i++) {
			m[i] = gta4l_read32((uintptr_t)mdss, i * 4u);
		}
	}
	if (cc != 0) {
		for (i = 0; i < 4u; i++) {
			c[i] = gta4l_read32((uintptr_t)cc, i * 4u);
		}
	}

	panic("GTA4L-DSI DUMP map=%u%u%u%u%u\n"
	    "DSI0 0x00: %08x %08x %08x %08x\n"
	    "DSI0 0x10: %08x %08x %08x %08x\n"
	    "DSI1 0x00: %08x %08x %08x %08x\n"
	    "DSI1 0x10: %08x %08x %08x %08x\n"
	    "PHY  0x00: %08x %08x %08x %08x\n"
	    "MDSS 0x00: %08x %08x %08x %08x\n"
	    "CC   0x00: %08x %08x %08x %08x",
	    dsi0 != 0, dsi1 != 0, phy != 0, mdss != 0, cc != 0,
	    d0[0], d0[1], d0[2], d0[3], d0[4], d0[5], d0[6], d0[7],
	    d1[0], d1[1], d1[2], d1[3], d1[4], d1[5], d1[6], d1[7],
	    p[0], p[1], p[2], p[3],
	    m[0], m[1], m[2], m[3],
	    c[0], c[1], c[2], c[3]);
}

static void
gta4l_snapshot_words(uintptr_t base, uint32_t *words)
{
	uint32_t i;
	for (i = 0; i < GTA4L_HANDOFF_WORDS; i++) {
		words[i] = gta4l_read32(base, i * 4u);
	}
}

void
gta4l_handoff_audit_run(void)
{
	int enabled = 0;
	uintptr_t dsi_map;
	uintptr_t phy_map;
	uintptr_t mdss_map;
	uintptr_t cc_map;
	uint32_t dsi[GTA4L_HANDOFF_WORDS];
	uint32_t phy[GTA4L_HANDOFF_WORDS];
	uint32_t mdss[GTA4L_HANDOFF_WORDS];
	uint32_t cc[GTA4L_HANDOFF_WORDS];
	uint32_t press[3] = {0, 0, 0};
	uint32_t release[3] = {0, 0, 0};
	uint32_t errors = 0;
	uint32_t last = 0;
	uint32_t have_last = 0;
	uint32_t sample;
	uint32_t bit;
	int spmi_ok = 0;
	int pon = -1;
	int gpio = -1;

	if (gta4l_handoff_audit_ran) {
		return;
	}
	{
		int backlight = 1;
		int diagnostic = 0;

		if (PE_parse_boot_argn(GTA4L_BACKLIGHT_ARG, &backlight,
		    sizeof(backlight)) && backlight == 0) {
			backlight = 0;
		}
		{
			int bright = 0;
			if (PE_parse_boot_argn(GTA4L_DSI_BRIGHTNESS_ARG, &bright,
			    sizeof(bright)) && bright == 1) {
				extern void gta4l_dsi_brightness_run(void);
				gta4l_handoff_audit_ran = 1;
				diagnostic = 1;
				gta4l_dsi_brightness_run();
			}
		}
		{
			int dump = 0;
			if (PE_parse_boot_argn(GTA4L_DSI_DUMP_ARG, &dump,
			    sizeof(dump)) && dump == 1) {
				gta4l_handoff_audit_ran = 1;
				diagnostic = 1;
				gta4l_dsi_dump_run();
			}
		}
		if (!PE_parse_boot_argn(GTA4L_HANDOFF_AUDIT_ARG, &enabled,
		    sizeof(enabled)) || enabled != 1) {
			if (!diagnostic && backlight != 0) {
				gta4l_handoff_audit_ran = 1;
				gta4l_backlight_start();
			}
			return;
		}
		gta4l_handoff_audit_ran = 1;
	}

	dsi_map = ml_io_map(GTA4L_DSI0_BASE, GTA4L_DSI0_SIZE);
	phy_map = ml_io_map(GTA4L_DSI_PHY_BASE, GTA4L_DSI_PHY_SIZE);
	mdss_map = ml_io_map(GTA4L_MDSS_BASE, GTA4L_MDSS_SIZE);
	cc_map = ml_io_map(GTA4L_DISP_CC_BASE, GTA4L_DISP_CC_SIZE);
	dsi[0] = dsi[1] = dsi[2] = dsi[3] = 0;
	dsi[4] = dsi[5] = dsi[6] = dsi[7] = 0;
	phy[0] = phy[1] = phy[2] = phy[3] = 0;
	phy[4] = phy[5] = phy[6] = phy[7] = 0;
	mdss[0] = mdss[1] = mdss[2] = mdss[3] = 0;
	mdss[4] = mdss[5] = mdss[6] = mdss[7] = 0;
	cc[0] = cc[1] = cc[2] = cc[3] = 0;
	cc[4] = cc[5] = cc[6] = cc[7] = 0;
	if (dsi_map != 0) {
		gta4l_snapshot_words((uintptr_t)dsi_map, dsi);
	}
	if (phy_map != 0) {
		gta4l_snapshot_words((uintptr_t)phy_map, phy);
	}
	if (mdss_map != 0) {
		gta4l_snapshot_words((uintptr_t)mdss_map, mdss);
	}
	if (cc_map != 0) {
		gta4l_snapshot_words((uintptr_t)cc_map, cc);
	}

	spmi_ok = gta4l_spmi_open();
	if (spmi_ok) {
		for (sample = 0; sample < GTA4L_HANDOFF_POLL_SAMPLES; sample++) {
			uint32_t pressed = 0;
			pon = gta4l_spmi_read8(GTA4L_PM6125_PON_STATUS);
			gpio = gta4l_spmi_read8(GTA4L_PM6125_GPIO5_STATUS);
			if (pon < 0 || gpio < 0) {
				errors++;
			} else {
				if (pon & 0x01) {
					pressed |= 1u << 0;
				}
				if (pon & 0x02) {
					pressed |= 1u << 1;
				}
				if ((gpio & 0x01) == 0) {
					pressed |= 1u << 2;
				}
				if (have_last) {
					for (bit = 0; bit < 3; bit++) {
						if ((pressed ^ last) &
						    (1u << bit)) {
							if (pressed &
							    (1u << bit)) {
								press[bit]++;
							} else {
								release[bit]++;
							}
						}
					}
				}
				last = pressed;
				have_last = 1;
			}
			IODelay(GTA4L_HANDOFF_POLL_US);
		}
	}

	panic("GTA4L-HANDOFF OK spmi=%d v=%08x n=%u pon=%02x gpio=%02x "
	    "pwr=%u/%u vdn=%u/%u vup=%u/%u err=%u\n"
	    "DSI  %08x %08x %08x %08x %08x %08x %08x %08x\n"
	    "PHY  %08x %08x %08x %08x %08x %08x %08x %08x\n"
	    "MDSS %08x %08x %08x %08x %08x %08x %08x %08x\n"
	    "CC   %08x %08x %08x %08x %08x %08x %08x %08x",
	    spmi_ok, (unsigned int)gta4l_spmi_ctx.version,
	    (unsigned int)gta4l_spmi_ctx.count,
	    pon < 0 ? 0xffu : (unsigned int)pon,
	    gpio < 0 ? 0xffu : (unsigned int)gpio,
	    (unsigned int)press[0], (unsigned int)release[0],
	    (unsigned int)press[1], (unsigned int)release[1],
	    (unsigned int)press[2], (unsigned int)release[2],
	    (unsigned int)errors,
	    dsi[0], dsi[1], dsi[2], dsi[3], dsi[4], dsi[5], dsi[6], dsi[7],
	    phy[0], phy[1], phy[2], phy[3], phy[4], phy[5], phy[6], phy[7],
	    mdss[0], mdss[1], mdss[2], mdss[3], mdss[4], mdss[5], mdss[6],
	    mdss[7],
	    cc[0], cc[1], cc[2], cc[3], cc[4], cc[5], cc[6], cc[7]);
}
