/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * gta4l read-only handoff audit. See Gta4lHandoffAudit.h and
 * docs/buttons-audit.md, docs/brightness-audit.md.
 *
 * The only MMIO store in this file is the SPMI observer command word. Every
 * PMIC access is a read transaction; every DSI, PHY, MDSS and clock access is
 * a load. The probe is called once from bsd_init, before XNU changes display
 * or PMIC state, and panics with the captured values so the RAM-only result
 * needs no persistent storage.
 */
#include <sys/types.h>
#include <pexpert/pexpert.h>
#include <machine/machine_routines.h>
#include <kern/debug.h>

#include "Gta4lHandoffAudit.h"

void gta4l_handoff_audit_run(void);
extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern void IODelay(unsigned int microseconds);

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
gta4l_spmi_read8(struct gta4l_spmi *spmi, uint16_t address)
{
	uint16_t ppid = (uint16_t)((address >> 8) & 0xffu);
	uint16_t apid = gta4l_apid_map[ppid];
	uintptr_t channel;
	uint32_t command;
	uint32_t status = 0;
	uint32_t i;

	if (apid == GTA4L_SPMI_APID_INVALID) {
		return -1;
	}
	channel = spmi->obs + spmi->apid_stride * apid;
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
	uintptr_t spmi_core_map;
	uintptr_t spmi_obs_map;
	uintptr_t dsi_map;
	uintptr_t phy_map;
	uintptr_t mdss_map;
	uintptr_t cc_map;
	struct gta4l_spmi spmi;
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
	if (!PE_parse_boot_argn(GTA4L_HANDOFF_AUDIT_ARG, &enabled,
	    sizeof(enabled)) || enabled != 1) {
		return;
	}
	gta4l_handoff_audit_ran = 1;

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

	spmi.core = 0;
	spmi.obs = 0;
	spmi.version = 0;
	spmi.count = 0;
	spmi.map_offset = 0;
	spmi.apid_stride = 0;

	spmi_core_map = ml_io_map(GTA4L_SPMI_CORE_BASE,
	    GTA4L_SPMI_CORE_SIZE);
	spmi_obs_map = ml_io_map(GTA4L_SPMI_OBS_BASE,
	    GTA4L_SPMI_OBS_SIZE);
	if (spmi_core_map != 0 && spmi_obs_map != 0) {
		spmi.core = (uintptr_t)spmi_core_map;
		spmi.obs = (uintptr_t)spmi_obs_map;
		spmi_ok = gta4l_spmi_init(&spmi);
	}

	if (spmi_ok) {
		for (sample = 0; sample < GTA4L_HANDOFF_POLL_SAMPLES; sample++) {
			uint32_t pressed = 0;
			pon = gta4l_spmi_read8(&spmi, GTA4L_PM6125_PON_STATUS);
			gpio = gta4l_spmi_read8(&spmi,
			    GTA4L_PM6125_GPIO5_STATUS);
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
	    spmi_ok, (unsigned int)spmi.version, (unsigned int)spmi.count,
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
