// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * gta4l read-only battery service.
 *
 * A background kernel thread samples PMI632 (SPMI USID 2) through the SPMI v5
 * observer: QGauge voltage/current/presence, SMB5 charger status, USBIN
 * presence and Type-C sink status. The Rung B3a persistence keeper is on by
 * default (gta4l-chg-persist=0 restores read-only); it writes two allowlisted
 * PMI632 registers through single-APID
 * SPMI v5 channel pages: the watchdog pet (0x1643) and the charge-enable
 * command (0x1042) for stage-7 recovery. No other PMIC writes are made.
 * The QGauge model produces a Gta4lBattery IOPMPowerSource update.
 */
#include <sys/types.h>
#include <pexpert/pexpert.h>
#include <machine/machine_routines.h>
#include <kern/thread.h>
#include <kern/debug.h>
#include <kern/clock.h>

#include "Gta4lBattery.h"

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern void IODelay(unsigned int microseconds);
extern void IOSleep(unsigned int milliseconds);
extern void thread_terminate(thread_t thread);

#define BATT_SPMI_CORE_BASE 0x01c40000u
#define BATT_SPMI_CORE_SIZE 0x3000u
#define BATT_SPMI_CNFG_BASE 0x01c0a000u
#define BATT_SPMI_CNFG_SIZE 0x1000u
#define BATT_SPMI_OWNERSHIP 0x0700u
#define BATT_SPMI_CHNLS_BASE 0x01e00000u
#define BATT_SPMI_CHNLS_SIZE 0x1000u
#define BATT_SPMI_CHNLS_STRIDE 0x10000u
#define BATT_SPMI_OBS_BASE 0x03e00000u
#define BATT_SPMI_OBS_SIZE 0x100000u
#define BATT_SPMI_VERSION 0x0000u
#define BATT_SPMI_FEATURES 0x0004u
#define BATT_SPMI_MAP_V5 0x0900u
#define BATT_SPMI_MAP_V7 0x2000u
#define BATT_SPMI_MAP_STRIDE 0x0004u
#define BATT_SPMI_APID_MAX 512u
#define BATT_SPMI_APID_INVALID 0xffffu
#define BATT_SPMI_OBS_CMD 0x00u
#define BATT_SPMI_OBS_STATUS 0x08u
#define BATT_SPMI_OBS_RDATA0 0x18u
#define BATT_SPMI_STATUS_DONE (1u << 0)
#define BATT_SPMI_STATUS_FAIL (1u << 1)
#define BATT_SPMI_STATUS_DENIED (1u << 2)
#define BATT_SPMI_STATUS_DROPPED (1u << 3)
#define BATT_SPMI_CMD_READ 15u
#define BATT_SPMI_CMD_WRITE 0u
#define BATT_SPMI_WDATA0 0x10u
#define BATT_SPMI_POLL_LIMIT 10000u
#define BATT_SPMI_STATUS_ERRORS (BATT_SPMI_STATUS_FAIL | \
    BATT_SPMI_STATUS_DENIED | BATT_SPMI_STATUS_DROPPED)

#define BATT_PMI632_USID 2u
#define BATT_QG_PERIPH 0x48u
#define BATT_QG_SUBTYPE 0x05u
#define BATT_QG_STATUS1 0x08u
#define BATT_QG_V_DATA0 0xc0u
#define BATT_QG_I_DATA0 0xc2u
#define BATT_SMB5_PERIPH 0x10u
#define BATT_SMB5_STATUS1 0x06u
#define BATT_USB_PERIPH 0x13u
#define BATT_USBIN_STATUS 0x10u
#define BATT_USBIN_INPUT_STATUS 0x06u
#define BATT_MISC_PERIPH 0x16u
#define BATT_MISC_WDOG_PET 0x43u
#define BATT_SMB5_STATUS2 0x07u
#define BATT_SMB5_STATUS7 0x0du
#define BATT_SMB5_CHG_ENABLE_CMD 0x42u
#define BATT_DCDC_PERIPH 0x11u
#define BATT_DCDC_CMD_OTG 0x40u
#define BATT_TYPEC_PERIPH 0x15u
#define BATT_TYPEC_STATUS 0x06u
#define BATT_USBIN_PLUGIN (1u << 4)
#define BATT_OTG_EN (1u << 0)
#define BATT_CHG_STATUS_MASK 0x7u

struct batt_spmi {
	uintptr_t core;
	uintptr_t cnfg;
	uintptr_t obs;
	uintptr_t ch210;
	uintptr_t ch216;
	int wr_ready;
	uint32_t version;
	uint32_t count;
	uint32_t map_offset;
	uint32_t apid_stride;
};

static struct batt_spmi batt_spmi_ctx;
static uint16_t batt_apid_map[4096];
static int batt_spmi_ready;
static int batt_started;
static int batt_persist_disabled;

void gta4l_battery_start(void);
static void batt_thread(void *, wait_result_t) __attribute__((noreturn));

static inline uint32_t
batt_read32(uintptr_t base, uint32_t offset)
{
	return *(volatile uint32_t *)(base + offset);
}

static inline void
batt_write32(uintptr_t base, uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)(base + offset) = value;
}

static uint16_t
batt_ee0_apid(uint32_t ppid)
{
	uint32_t apid;

	for (apid = 0; apid < batt_spmi_ctx.count; apid++) {
		uint32_t value = batt_read32(batt_spmi_ctx.core,
		    batt_spmi_ctx.map_offset + BATT_SPMI_MAP_STRIDE * apid);
		uint32_t owner;

		if (value == 0u || ((value >> 8) & 0xfffu) != ppid) {
			continue;
		}
		owner = batt_read32(batt_spmi_ctx.cnfg,
		    BATT_SPMI_OWNERSHIP + 4u * apid) & 0x7u;
		if (owner == 0u) {
			return (uint16_t)apid;
		}
	}
	return BATT_SPMI_APID_INVALID;
}

static int
batt_spmi_open(int persist_mode)
{
	uintptr_t core;
	uintptr_t cnfg;
	uintptr_t obs;
	uint32_t apid;
	uint32_t i;

	if (batt_spmi_ready) {
		return 1;
	}
	core = ml_io_map(BATT_SPMI_CORE_BASE, BATT_SPMI_CORE_SIZE);
	cnfg = ml_io_map(BATT_SPMI_CNFG_BASE, BATT_SPMI_CNFG_SIZE);
	obs = ml_io_map(BATT_SPMI_OBS_BASE, BATT_SPMI_OBS_SIZE);
	if (core == 0 || cnfg == 0 || obs == 0) {
		return 0;
	}
	batt_spmi_ctx.core = (uintptr_t)core;
	batt_spmi_ctx.cnfg = (uintptr_t)cnfg;
	batt_spmi_ctx.obs = (uintptr_t)obs;
	batt_spmi_ctx.version = batt_read32(batt_spmi_ctx.core,
	    BATT_SPMI_VERSION);
	if (batt_spmi_ctx.version >= 0x50000000u &&
	    batt_spmi_ctx.version < 0x70000000u) {
		batt_spmi_ctx.map_offset = BATT_SPMI_MAP_V5;
		batt_spmi_ctx.apid_stride = 0x80u;
	} else if (batt_spmi_ctx.version >= 0x70000000u &&
	    batt_spmi_ctx.version < 0x80000000u) {
		batt_spmi_ctx.map_offset = BATT_SPMI_MAP_V7;
		batt_spmi_ctx.apid_stride = 0x20u;
	} else {
		return 0;
	}
	batt_spmi_ctx.count = batt_read32(batt_spmi_ctx.core,
	    BATT_SPMI_FEATURES) & 0x7ffu;
	if (batt_spmi_ctx.count > BATT_SPMI_APID_MAX) {
		batt_spmi_ctx.count = BATT_SPMI_APID_MAX;
	}
	for (i = 0; i < 4096u; i++) {
		batt_apid_map[i] = BATT_SPMI_APID_INVALID;
	}
	for (apid = 0; apid < batt_spmi_ctx.count; apid++) {
		uint32_t value = batt_read32(batt_spmi_ctx.core,
		    batt_spmi_ctx.map_offset + BATT_SPMI_MAP_STRIDE * apid);
		uint32_t ppid;

		if (value == 0u) {
			continue;
		}
		ppid = (value >> 8) & 0xfffu;
		if (batt_apid_map[ppid] == BATT_SPMI_APID_INVALID) {
			batt_apid_map[ppid] = (uint16_t)apid;
		}
	}
	if (persist_mode >= 1) {
		uint16_t a210 = batt_ee0_apid(0x210u);
		uint16_t a216 = batt_ee0_apid(0x216u);

		if (a210 != BATT_SPMI_APID_INVALID &&
		    a216 != BATT_SPMI_APID_INVALID) {
			batt_spmi_ctx.ch210 = (uintptr_t)ml_io_map(
			    BATT_SPMI_CHNLS_BASE +
			    BATT_SPMI_CHNLS_STRIDE * a210, BATT_SPMI_CHNLS_SIZE);
			batt_spmi_ctx.ch216 = (uintptr_t)ml_io_map(
			    BATT_SPMI_CHNLS_BASE +
			    BATT_SPMI_CHNLS_STRIDE * a216, BATT_SPMI_CHNLS_SIZE);
			if (batt_spmi_ctx.ch210 != 0 &&
			    batt_spmi_ctx.ch216 != 0) {
				batt_spmi_ctx.wr_ready = 1;
			}
		}
	}
	batt_spmi_ready = 1;
	return 1;
}

static int
batt_spmi_read8(uint32_t periph, uint32_t offset)
{
	uint32_t ppid = (BATT_PMI632_USID << 8) | (periph & 0xffu);
	uint16_t apid = batt_apid_map[ppid & 0xfffu];
	uintptr_t channel;
	uint32_t command;
	uint32_t status = 0;
	uint32_t i;

	if (!batt_spmi_ready || apid == BATT_SPMI_APID_INVALID) {
		return -1;
	}
	channel = batt_spmi_ctx.obs + batt_spmi_ctx.apid_stride * apid;
	command = (BATT_SPMI_CMD_READ << 27) |
	    ((offset & 0xffu) << 4);
	/* The only store in this file: the observer read command word. */
	batt_write32(channel, BATT_SPMI_OBS_CMD, command);
	__asm__ volatile("dsb sy" ::: "memory");
	for (i = 0; i < BATT_SPMI_POLL_LIMIT; i++) {
		status = batt_read32(channel, BATT_SPMI_OBS_STATUS);
		if (status & BATT_SPMI_STATUS_DONE) {
			break;
		}
		IODelay(1);
	}
	if ((status & BATT_SPMI_STATUS_DONE) == 0u) {
		return -2;
	}
	if (status & (BATT_SPMI_STATUS_FAIL | BATT_SPMI_STATUS_DENIED |
	    BATT_SPMI_STATUS_DROPPED)) {
		return -3;
	}
	__asm__ volatile("dmb sy" ::: "memory");
	return (int)(batt_read32(channel, BATT_SPMI_OBS_RDATA0) & 0xffu);
}

/* Rung B3a write: only the two allowlisted PMI632 registers reach this. */
static int
batt_spmi_write8(uintptr_t channel, uint32_t offset, uint32_t value)
{
	uint32_t status = 0;
	uint32_t command;
	uint32_t i;

	if (!batt_spmi_ctx.wr_ready || channel == 0 || offset > 0xffu) {
		return -1;
	}
	if (!((channel == batt_spmi_ctx.ch216 && offset == BATT_MISC_WDOG_PET) ||
	    (channel == batt_spmi_ctx.ch210 &&
	    offset == BATT_SMB5_CHG_ENABLE_CMD))) {
		return -1;
	}
	batt_write32(channel, BATT_SPMI_WDATA0, value & 0xffu);
	__asm__ volatile("dsb sy" ::: "memory");
	command = (BATT_SPMI_CMD_WRITE << 27) | ((offset & 0xffu) << 4);
	batt_write32(channel, BATT_SPMI_OBS_CMD, command);
	__asm__ volatile("dsb sy" ::: "memory");
	for (i = 0; i < BATT_SPMI_POLL_LIMIT; i++) {
		status = batt_read32(channel, BATT_SPMI_OBS_STATUS);
		if (status & BATT_SPMI_STATUS_DONE) {
			break;
		}
		IODelay(1);
	}
	if ((status & BATT_SPMI_STATUS_DONE) == 0u) {
		return -2;
	}
	if (status & BATT_SPMI_STATUS_ERRORS) {
		return -3;
	}
	__asm__ volatile("dmb sy" ::: "memory");
	return 0;
}

static int batt_pet_logged;

static void
batt_persist_apply(const struct gta4l_persist_decision *decision)
{
	int rc;

	if (decision->pet && !batt_persist_disabled) {
		rc = batt_spmi_write8(batt_spmi_ctx.ch216,
		    BATT_MISC_WDOG_PET, 1u);
		if (rc != 0 || !batt_pet_logged) {
			kprintf("GTA4L-BATT keeper pet err=%d\n", rc);
		}
		if (rc == 0) {
			batt_pet_logged = 1;
		}
		if (rc != 0) {
			batt_persist_disabled = 1;
		}
	}
	if (decision->recover && !batt_persist_disabled) {
		int rc1;
		int rc2 = -1;
		int tries;

		rc1 = batt_spmi_write8(batt_spmi_ctx.ch210,
		    BATT_SMB5_CHG_ENABLE_CMD, 0u);
		if (rc1 != 0) {
			batt_persist_disabled = 1;
			kprintf("GTA4L-BATT keeper recover off err=%d\n", rc1);
			return;
		}
		IOSleep(100);
		for (tries = 0; tries < 3; tries++) {
			rc2 = batt_spmi_write8(batt_spmi_ctx.ch210,
			    BATT_SMB5_CHG_ENABLE_CMD, 1u);
			if (rc2 == 0) {
				break;
			}
		}
		kprintf("GTA4L-BATT keeper recover on err=%d\n", rc2);
		if (rc2 != 0) {
			batt_persist_disabled = 1;
		}
	}
}

static uint64_t
batt_now_ms(void)
{
	uint64_t abstime = 0;
	uint64_t nanoseconds = 0;

	clock_get_uptime(&abstime);
	absolutetime_to_nanoseconds(abstime, &nanoseconds);
	return nanoseconds / 1000000u;
}

/* Read-only SPMI v5 ownership audit for one PMI632 PPID (Rung B3.0). */
static void
batt_log_ownership(uint32_t ppid)
{
	uint32_t apid;
	uint32_t found = 0;

	for (apid = 0; apid < batt_spmi_ctx.count; apid++) {
		uint32_t value = batt_read32(batt_spmi_ctx.core,
		    batt_spmi_ctx.map_offset + BATT_SPMI_MAP_STRIDE * apid);
		uint32_t owner;

		if (value == 0u || ((value >> 8) & 0xfffu) != ppid) {
			continue;
		}
		owner = batt_read32(batt_spmi_ctx.cnfg,
		    BATT_SPMI_OWNERSHIP + 4u * apid) & 0x7u;
		kprintf("GTA4L-BATT own ppid=%03x apid=%u ee=%u\n",
		    ppid, apid, owner);
		if (owner == 0u) {
			found++;
		}
	}
	if (found == 0u) {
		kprintf("GTA4L-BATT own ppid=%03x no-ee0\n", ppid);
	}
}

/* Read-only U8 charger/watchdog snapshot (Rung B3.0). */
static void
batt_log_u8(void)
{
	int wd_cfg = batt_spmi_read8(0x16u, 0x51u);
	int bite_cfg = batt_spmi_read8(0x16u, 0x53u);
	int st2 = batt_spmi_read8(0x10u, 0x07u);
	int st7 = batt_spmi_read8(0x10u, 0x0du);
	int en_cmd = batt_spmi_read8(0x10u, 0x42u);
	int usbin = batt_spmi_read8(0x13u, 0x06u);
	int apsd = batt_spmi_read8(0x13u, 0x07u);
	int apsd_res = batt_spmi_read8(0x13u, 0x08u);
	int aicl = batt_spmi_read8(0x13u, 0x80u);
	int icl = batt_spmi_read8(0x11u, 0x07u);
	int tc_cfg = batt_spmi_read8(0x15u, 0x44u);
	int tc_misc = batt_spmi_read8(0x15u, 0x0bu);

	kprintf("GTA4L-BATT u8 wd=%02x/%02x st2=%02x st7=%02x en=%02x "
	    "usbin=%02x apsd=%02x/%02x aicl=%02x icl=%02x tc=%02x/%02x\n",
	    (unsigned)wd_cfg, (unsigned)bite_cfg, (unsigned)st2,
	    (unsigned)st7, (unsigned)en_cmd, (unsigned)usbin,
	    (unsigned)apsd, (unsigned)apsd_res, (unsigned)aicl,
	    (unsigned)icl, (unsigned)tc_cfg, (unsigned)tc_misc);
}

static int
batt_read_u16(uint32_t periph, uint32_t offset, int *raw)
{
	int lo = batt_spmi_read8(periph, offset);
	int hi = batt_spmi_read8(periph, offset + 1u);

	if (lo < 0 || hi < 0) {
		return -1;
	}
	*raw = lo | (hi << 8);
	return 0;
}

static int
batt_sample(struct gta4l_battery_inputs *in)
{
	int present;
	int plug;
	int st1;
	int typec;

	in->now_ms = batt_now_ms();
	in->voltage_raw = -1;
	in->current_raw = -1;
	if (batt_read_u16(BATT_QG_PERIPH, BATT_QG_V_DATA0,
	    &in->voltage_raw) != 0) {
		in->voltage_raw = -1;
	}
	if (batt_read_u16(BATT_QG_PERIPH, BATT_QG_I_DATA0,
	    &in->current_raw) != 0) {
		in->current_raw = -1;
	}
	{
		int sub = batt_spmi_read8(BATT_QG_PERIPH, BATT_QG_SUBTYPE);

		in->subtype = sub >= 0 ? sub : -1;
	}
	{
		int st = batt_spmi_read8(BATT_QG_PERIPH, BATT_QG_STATUS1);

		if (st >= 0) {
			present = (st & 1) != 0;
			in->present_raw = present;
		} else {
			in->present_raw = -1;
		}
	}
	plug = batt_spmi_read8(BATT_USB_PERIPH, BATT_USBIN_STATUS);
	in->usb_plug = plug >= 0 ? ((plug & BATT_USBIN_PLUGIN) != 0) : -1;
	{
		int dc = batt_spmi_read8(BATT_DCDC_PERIPH, BATT_DCDC_CMD_OTG);

		in->otg = dc >= 0 ? ((dc & BATT_OTG_EN) != 0) : -1;
	}
	st1 = batt_spmi_read8(BATT_SMB5_PERIPH, BATT_SMB5_STATUS1);
	in->charger_status = st1 >= 0 ? (st1 & BATT_CHG_STATUS_MASK) : -1;
	typec = batt_spmi_read8(BATT_TYPEC_PERIPH, BATT_TYPEC_STATUS);
	in->typec_status = typec >= 0 ? typec : -1;
	typec = batt_spmi_read8(BATT_USB_PERIPH, BATT_USBIN_INPUT_STATUS);
	in->usbin_status = typec >= 0 ? typec : -1;
	typec = batt_spmi_read8(BATT_SMB5_PERIPH, BATT_SMB5_STATUS2);
	in->status2 = typec >= 0 ? typec : -1;
	typec = batt_spmi_read8(BATT_SMB5_PERIPH, BATT_SMB5_STATUS7);
	in->status7 = typec >= 0 ? typec : -1;
	typec = batt_spmi_read8(BATT_SMB5_PERIPH, BATT_SMB5_CHG_ENABLE_CMD);
	in->chg_enable = typec >= 0 ? typec : -1;
	return 0;
}

static void __attribute__((noreturn))
batt_thread(void *arg, wait_result_t wait_result)
{
	struct gta4l_battery_state state;
	struct gta4l_battery_sample sample;
	struct gta4l_battery_inputs in;
	struct gta4l_persist_decision persist_decision;
	int enabled = 1;
	int persist = 1;
	uint32_t last_logged = 0xffffffffu;
	int last_u8_ext = -1;
	int last_u8_stage = -1;
	int last_ext = -1;
	int last_chg = -1;
	int last_full = -1;
	int last_stage = -1;
	int last_soc = -1;

	(void)arg;
	(void)wait_result;
	IOSleep(1000);
	kprintf("GTA4L-BATT start enabled=%d\n",
	    PE_parse_boot_argn(GTA4L_BATTERY_ARG, &enabled,
	    sizeof(enabled)) ? enabled : 1);
	if (PE_parse_boot_argn(GTA4L_BATTERY_PERSIST_ARG, &persist,
	    sizeof(persist)) && persist != 0 && persist != 1) {
		kprintf("GTA4L-BATT persist=%d unsupported\n", persist);
		persist = 1;
	}
	kprintf("GTA4L-BATT persist=%d\n", persist);
	gta4l_battery_state_init(&state);
	if (batt_spmi_open(persist)) {
		kprintf("GTA4L-BATT SPMI v=%08x n=%u\n", batt_spmi_ctx.version,
		    batt_spmi_ctx.count);
		if (persist >= 1) {
			kprintf("GTA4L-BATT persist ready=%d\n",
			    batt_spmi_ctx.wr_ready);
		}
		batt_log_ownership(0x210u);
		batt_log_ownership(0x213u);
		batt_log_ownership(0x216u);
		batt_log_u8();
	} else {
		kprintf("GTA4L-BATT SPMI unavailable\n");
	}
	for (;;) {
		if (batt_spmi_ready) {
			in.now_ms = 0;
			if (batt_sample(&in) != 0) {
				kprintf("GTA4L-BATT sample failed\n");
			} else {
				gta4l_battery_step(&state, &in, &sample);
				if (sample.valid) {
					if (sample.external != last_ext ||
					    sample.charging != last_chg ||
					    sample.full != last_full ||
					    sample.stage != last_stage ||
					    sample.percent != last_soc ||
					    sample.samples == 1u ||
					    (sample.samples % 20u) == 0u) {
						last_ext = sample.external;
						last_chg = sample.charging;
						last_full = sample.full;
						last_stage = sample.stage;
						last_soc = sample.percent;
						kprintf("GTA4L-BATT p=%u ext=%d "
						    "chg=%d full=%d stg=%d soc=%d "
						    "v=%d i=%d ocv=%d raw=%04x/%04x\n",
						    sample.samples, sample.external,
						    sample.charging, sample.full,
						    sample.stage, sample.percent,
						    sample.voltage_mv,
						    sample.current_ma, sample.ocv_mv,
						    (unsigned)sample.voltage_raw &
						    0xffffu,
						    (unsigned)sample.current_raw &
						    0xffffu);
					}
					if (!sample.external) {
						batt_pet_logged = 0;
					}
					if (sample.external != last_u8_ext ||
					    sample.stage != last_u8_stage ||
					    sample.samples == 1u ||
					    (sample.samples % 20u) == 0u) {
						last_u8_ext = sample.external;
						last_u8_stage = sample.stage;
						batt_log_u8();
					}
					gta4l_battery_persist_step(&state, &in,
					    &sample, persist, &persist_decision);
					batt_persist_apply(&persist_decision);
					gta4l_battery_report(&sample);
				} else if (last_logged != in.now_ms) {
					last_logged = (uint32_t)in.now_ms;
					kprintf("GTA4L-BATT invalid raw=%d sub=%d "
					    "present=%d plug=%d otg=%d st=%d\n",
					    in.voltage_raw, in.subtype,
					    in.present_raw, in.usb_plug, in.otg,
					    in.charger_status);
				}
			}
		}
		IOSleep(GTA4L_BATTERY_POLL_MS);
	}
}

void
gta4l_battery_start(void)
{
	int enabled = 1;
	thread_t thread;

	if (PE_parse_boot_argn(GTA4L_BATTERY_ARG, &enabled,
	    sizeof(enabled)) && enabled == 0) {
		return;
	}
	if (batt_started) {
		return;
	}
	batt_started = 1;
	if (kernel_thread_start(batt_thread, 0, &thread) != KERN_SUCCESS) {
		kprintf("GTA4L-BATT thread=0\n");
		return;
	}
	thread_deallocate(thread);
}
