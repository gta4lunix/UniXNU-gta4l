// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * gta4l Rung R1 recovery reboot (18-only, opt-in with gta4l-r1=1).
 *
 * A kernel thread watches the debounced PM6125 button state. Volume-Up tap,
 * Volume-Down tap, then holding Power alone for GTA4L_RESET_HOLD_NS arms the
 * recovery target and calls reboot_kernel(RB_AUTOBOOT, "recovery") so APFS
 * and the persistent log sync before the reset. PE_halt_restart is installed
 * via atomic CAS; on a restart with recovery armed it writes the PM6125 PON
 * SOFT_RB_SPARE reason (0x088f, EE0-owned APID only) and the IMEM restart
 * cookie (0x0c12565c), reads both back, and issues PSCI SYSTEM_RESET. If the
 * PON owner, subtype, write, IMEM mapping or readback check fails it logs and
 * falls back to a normal PSCI SYSTEM_RESET. The only stores are the SPMI
 * observer command words, the allowlisted PON spare byte, the IMEM cookie
 * and the PSCI SMC; no misc, TCSR or eMMC write is made here.
 */
#include <sys/types.h>
#include <sys/reboot.h>
#include <pexpert/pexpert.h>
#include <machine/machine_routines.h>
#include <kern/thread.h>
#include <kern/debug.h>
#include <kern/clock.h>

#include "Gta4lHandoffAudit.h"
#include "Gta4lResetCore.h"

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);
extern void IODelay(unsigned int microseconds);
extern void IOSleep(unsigned int milliseconds);
extern void thread_terminate(thread_t thread);
extern void gta4l_log_flush_now(void);
extern int (*PE_halt_restart)(unsigned int type);
extern int PEReadNVRAMProperty(const char *symbol, void *value,
    unsigned int *len);

#define RST_SPMI_CORE_BASE 0x01c40000u
#define RST_SPMI_CORE_SIZE 0x3000u
#define RST_SPMI_CNFG_BASE 0x01c0a000u
#define RST_SPMI_CNFG_SIZE 0x1000u
#define RST_SPMI_OWNERSHIP 0x0700u
#define RST_SPMI_CHNLS_BASE 0x01e00000u
#define RST_SPMI_CHNLS_SIZE 0x1000u
#define RST_SPMI_CHNLS_STRIDE 0x10000u
#define RST_SPMI_OBS_BASE 0x03e00000u
#define RST_SPMI_OBS_SIZE 0x100000u
#define RST_SPMI_VERSION 0x0000u
#define RST_SPMI_FEATURES 0x0004u
#define RST_SPMI_MAP_V5 0x0900u
#define RST_SPMI_MAP_V7 0x2000u
#define RST_SPMI_APID_MAX 512u
#define RST_SPMI_OBS_CMD 0x00u
#define RST_SPMI_OBS_STATUS 0x08u
#define RST_SPMI_OBS_RDATA0 0x18u
#define RST_SPMI_WDATA0 0x10u
#define RST_SPMI_STATUS_DONE (1u << 0)
#define RST_SPMI_STATUS_ERRORS 0x0eu
#define RST_SPMI_CMD_READ 15u
#define RST_SPMI_CMD_WRITE 0u
#define RST_SPMI_POLL_LIMIT 10000u
#define RST_SPMI_PON_PPID 0x008u
#define RST_SPMI_PON_SUBTYPE 0x05u
#define RST_SPMI_PON_SUBTYPE_GEN2 0x04u
#define RST_SPMI_PON_SPARE 0x8fu

#define RST_IMEM_BASE 0x0c125000u
#define RST_IMEM_SIZE 0x1000u

#define RST_PSCI_SYSTEM_OFF 0x84000008ull
#define RST_PSCI_SYSTEM_RESET 0x84000009ull

/* IOKit/IOKit/IOPlatformExpert.h enum values used by halt_all_cpus. */
#define RST_KPE_HALT_CPU 0u
#define RST_KPE_RESTART_CPU 1u
#define RST_KPE_UPS_DELAY_HALT_CPU 3u
#define RST_KPE_PANIC_RESTART_CPU 4u
#define RST_KPE_PANIC_RESTART_CPU_NOCALLOUTS 8u

struct r1_ctx {
	uintptr_t core;
	uintptr_t cnfg;
	uintptr_t obs;
	uintptr_t obs_ch;
	uintptr_t wr_ch;
	uintptr_t imem;
	uint32_t map_offset;
	uint32_t stride;
	uint32_t count;
	uint16_t pon_apid;
	int spmi_ready;
	int wr_ready;
	int gen2;
};

static struct r1_ctx r1;
static struct gta4l_reset_sm r1_sm;
static volatile int r1_armed;
static volatile int r1_started;
static volatile int r1_ready;
static volatile int r1_auto_boot_off_seen;

void gta4l_reset_start(void);
void gta4l_panic_recovery(void);
static void r1_thread(void *, wait_result_t) __attribute__((noreturn));

/* lockdownd's EnterRecovery sets the NVRAM variable auto-boot=CFData("false")
 * through the /options IODTNVRAM before asking launchd to reboot. */
static int
r1_auto_boot_off(void)
{
	char value[8];
	unsigned int len = sizeof(value);

	if (!PEReadNVRAMProperty("auto-boot", value, &len) || len != 5u) {
		return 0;
	}
	return value[0] == 'f' && value[1] == 'a' && value[2] == 'l' &&
	    value[3] == 's' && value[4] == 'e';
}

static inline uint32_t
r1_read32(uintptr_t base, uint32_t offset)
{
	return *(volatile uint32_t *)(base + offset);
}

static inline void
r1_write32(uintptr_t base, uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)(base + offset) = value;
}

static uint64_t
r1_smc(uint64_t fn)
{
	register uint64_t x0 __asm__("x0") = fn;
	register uint64_t x1 __asm__("x1") = 0;
	register uint64_t x2 __asm__("x2") = 0;
	register uint64_t x3 __asm__("x3") = 0;

	__asm__ volatile("smc #0"
	    : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
	    :
	    : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12",
	    "x13", "x14", "x15", "x16", "x17", "memory");
	return x0;
}

static int
r1_spmi_read8(struct r1_ctx *s, uint32_t offset)
{
	uint32_t command;
	uint32_t status = 0;
	uint32_t i;

	if (!s->spmi_ready || s->obs_ch == 0u) {
		return -1;
	}
	command = (RST_SPMI_CMD_READ << 27) | ((offset & 0xffu) << 4);
	r1_write32(s->obs_ch, RST_SPMI_OBS_CMD, command);
	__asm__ volatile("dsb sy" ::: "memory");
	for (i = 0; i < RST_SPMI_POLL_LIMIT; i++) {
		status = r1_read32(s->obs_ch, RST_SPMI_OBS_STATUS);
		if (status & RST_SPMI_STATUS_DONE) {
			break;
		}
		IODelay(1);
	}
	if ((status & RST_SPMI_STATUS_DONE) == 0u) {
		return -2;
	}
	if (status & RST_SPMI_STATUS_ERRORS) {
		return -3;
	}
	__asm__ volatile("dmb sy" ::: "memory");
	return (int)(r1_read32(s->obs_ch, RST_SPMI_OBS_RDATA0) & 0xffu);
}

/* Rung R1 write: only the PM6125 PON SOFT_RB_SPARE byte reaches this. */
static int
r1_spmi_write8(struct r1_ctx *s, uint32_t offset, uint32_t value)
{
	uint32_t command;
	uint32_t status = 0;
	uint32_t i;

	if (!s->wr_ready || s->wr_ch == 0u ||
	    offset != RST_SPMI_PON_SPARE) {
		return -1;
	}
	r1_write32(s->wr_ch, RST_SPMI_WDATA0, value & 0xffu);
	__asm__ volatile("dsb sy" ::: "memory");
	command = (RST_SPMI_CMD_WRITE << 27) | ((offset & 0xffu) << 4);
	r1_write32(s->wr_ch, RST_SPMI_OBS_CMD, command);
	__asm__ volatile("dsb sy" ::: "memory");
	for (i = 0; i < RST_SPMI_POLL_LIMIT; i++) {
		status = r1_read32(s->wr_ch, RST_SPMI_OBS_STATUS);
		if (status & RST_SPMI_STATUS_DONE) {
			break;
		}
		IODelay(1);
	}
	if ((status & RST_SPMI_STATUS_DONE) == 0u) {
		return -2;
	}
	if (status & RST_SPMI_STATUS_ERRORS) {
		return -3;
	}
	__asm__ volatile("dmb sy" ::: "memory");
	return 0;
}

static int
r1_spmi_open(struct r1_ctx *s)
{
	uintptr_t core;
	uintptr_t cnfg;
	uintptr_t obs;
	uint32_t version;
	uint32_t apid;

	core = ml_io_map(RST_SPMI_CORE_BASE, RST_SPMI_CORE_SIZE);
	cnfg = ml_io_map(RST_SPMI_CNFG_BASE, RST_SPMI_CNFG_SIZE);
	obs = ml_io_map(RST_SPMI_OBS_BASE, RST_SPMI_OBS_SIZE);
	if (core == 0u || cnfg == 0u || obs == 0u) {
		return 0;
	}
	s->core = core;
	s->cnfg = cnfg;
	s->obs = obs;
	version = r1_read32(core, RST_SPMI_VERSION);
	if (version >= 0x50000000u && version < 0x70000000u) {
		s->map_offset = RST_SPMI_MAP_V5;
		s->stride = 0x80u;
	} else if (version >= 0x70000000u && version < 0x80000000u) {
		s->map_offset = RST_SPMI_MAP_V7;
		s->stride = 0x20u;
	} else {
		return 0;
	}
	s->count = r1_read32(core, RST_SPMI_FEATURES) & 0x7ffu;
	if (s->count > RST_SPMI_APID_MAX) {
		s->count = RST_SPMI_APID_MAX;
	}
	s->pon_apid = 0xffffu;
	for (apid = 0; apid < s->count; apid++) {
		uint32_t value = r1_read32(core, s->map_offset + 4u * apid);
		uint32_t owner;

		if (value == 0u ||
		    ((value >> 8) & 0xfffu) != RST_SPMI_PON_PPID) {
			continue;
		}
		owner = r1_read32(cnfg, RST_SPMI_OWNERSHIP + 4u * apid) &
		    0x7u;
		if (owner == 0u) {
			s->pon_apid = (uint16_t)apid;
			break;
		}
	}
	s->spmi_ready = 1;
	if (s->pon_apid == 0xffffu) {
		return 1;
	}
	s->obs_ch = obs + s->stride * (uint32_t)s->pon_apid;
	s->wr_ch = (uintptr_t)ml_io_map(RST_SPMI_CHNLS_BASE +
	    RST_SPMI_CHNLS_STRIDE * (uint32_t)s->pon_apid,
	    RST_SPMI_CHNLS_SIZE);
	if (s->wr_ch != 0u &&
	    r1_spmi_read8(s, RST_SPMI_PON_SUBTYPE) ==
	    (int)RST_SPMI_PON_SUBTYPE_GEN2) {
		s->gen2 = 1;
	}
	if (s->wr_ch != 0u && s->gen2) {
		s->wr_ready = 1;
	}
	return 1;
}

static void __attribute__((noreturn))
r1_psci_reset(void)
{
	(void)r1_smc(RST_PSCI_SYSTEM_RESET);
	kprintf("GTA4L-R1 psci-returned\n");
	gta4l_log_flush_now();
	for (;;) {
		__asm__ volatile("wfi");
	}
}

static int
r1_halt_restart(unsigned int type)
{
	int restart;
	int armed;
	int old_raw;
	int want = 0;
	int rc = -1;
	int rb = -1;
	int ok = 0;

	if (type == RST_KPE_HALT_CPU || type == RST_KPE_UPS_DELAY_HALT_CPU) {
		kprintf("GTA4L-R1 halt type=%u\n", type);
		gta4l_log_flush_now();
		(void)r1_smc(RST_PSCI_SYSTEM_OFF);
		kprintf("GTA4L-R1 off-returned\n");
		gta4l_log_flush_now();
		r1_psci_reset();
	}
	restart = (type == RST_KPE_RESTART_CPU ||
	    type == RST_KPE_PANIC_RESTART_CPU ||
	    type == RST_KPE_PANIC_RESTART_CPU_NOCALLOUTS);
	if (!restart) {
		return -1;
	}
	armed = __atomic_load_n(&r1_armed, __ATOMIC_ACQUIRE);
	if (!armed && __atomic_load_n(&r1_auto_boot_off_seen,
	    __ATOMIC_ACQUIRE)) {
		armed = 1;
	}
	kprintf("GTA4L-R1 halt type=%u armed=%d\n", type, armed);
	gta4l_log_flush_now();
	if (armed) {
		old_raw = r1_spmi_read8(&r1, RST_SPMI_PON_SPARE);
		if (old_raw >= 0) {
			want = (int)gta4l_reset_pon_spare((uint8_t)old_raw,
			    GTA4L_RESET_PON_REASON_RECOVERY);
			rc = r1_spmi_write8(&r1, RST_SPMI_PON_SPARE,
			    (uint32_t)want);
			rb = r1_spmi_read8(&r1, RST_SPMI_PON_SPARE);
		}
		kprintf("GTA4L-R1 pon old=%d want=%02x wr=%d rb=%d\n",
		    old_raw, (unsigned)want, rc, rb);
		gta4l_log_flush_now();
		if (rc == 0 && rb == want) {
			if (r1.imem != 0u) {
				uint32_t imem_rb;

				r1_write32(r1.imem,
				    GTA4L_RESET_IMEM_RESTART_OFF,
				    GTA4L_RESET_IMEM_RECOVERY);
				__asm__ volatile("dsb sy" ::: "memory");
				imem_rb = r1_read32(r1.imem,
				    GTA4L_RESET_IMEM_RESTART_OFF);
				kprintf("GTA4L-R1 imem wr=%08x rb=%08x\n",
				    GTA4L_RESET_IMEM_RECOVERY, imem_rb);
				gta4l_log_flush_now();
				if (imem_rb == GTA4L_RESET_IMEM_RECOVERY) {
					ok = 1;
				}
			} else {
				kprintf("GTA4L-R1 imem nomap\n");
				gta4l_log_flush_now();
			}
		}
		kprintf("GTA4L-R1 reset recovery=%d\n", ok);
		gta4l_log_flush_now();
	}
	r1_psci_reset();
}

static void
r1_fire_recovery(void)
{
	__atomic_store_n(&r1_armed, 1, __ATOMIC_RELEASE);
	kprintf("GTA4L-R1 armed\n");
	gta4l_log_flush_now();
	/* RB_QUICK: sync, then host_reboot -> PE_halt_restart directly.
	 * Regular reboot_kernel would SIGTERM launchd and panic on
	 * this port because initproc_spawned never becomes true. */
	(void)reboot_kernel(RB_AUTOBOOT | RB_QUICK, "recovery");
	kprintf("GTA4L-R1 reboot-returned\n");
	gta4l_log_flush_now();
	__atomic_store_n(&r1_armed, 0, __ATOMIC_RELEASE);
}

/* The panic screen's copy of the panic message (patch-gta4l-entry-probe.py PANIC_TEXT, filled only while it is empty), which
 * gta4l_panic_recovery hands to the eMMC log (Gta4lEmmcBlock.cpp gta4l_log_panic_flush) before the reset: with the display
 * scanning another surface the panic screen itself may not be visible. */
char boot_progress_panic_text[2048];
extern void gta4l_log_panic_flush(const char *text) __attribute__((weak));

/* Panic-context recovery: reuse the R1 reset path with no locks, allocation,
 * logging or sync. The panic screen calls this after a short delay; when the
 * recovery cookie is readable it resets straight back into TWRP. */
void
gta4l_panic_recovery(void)
{
	int old_raw;
	int want;
	int rc;
	int rb;

	if (gta4l_log_panic_flush != NULL) {
		gta4l_log_panic_flush(boot_progress_panic_text);
	}
	if (!__atomic_load_n(&r1_ready, __ATOMIC_ACQUIRE)) {
		return;
	}
	old_raw = r1_spmi_read8(&r1, RST_SPMI_PON_SPARE);
	if (old_raw < 0) {
		return;
	}
	want = (int)gta4l_reset_pon_spare((uint8_t)old_raw,
	    GTA4L_RESET_PON_REASON_RECOVERY);
	rc = r1_spmi_write8(&r1, RST_SPMI_PON_SPARE, (uint32_t)want);
	rb = r1_spmi_read8(&r1, RST_SPMI_PON_SPARE);
	if (rc != 0 || rb != want || r1.imem == 0u) {
		return;
	}
	r1_write32(r1.imem, GTA4L_RESET_IMEM_RESTART_OFF,
	    GTA4L_RESET_IMEM_RECOVERY);
	__asm__ volatile("dsb sy" ::: "memory");
	if (r1_read32(r1.imem, GTA4L_RESET_IMEM_RESTART_OFF) !=
	    GTA4L_RESET_IMEM_RECOVERY) {
		return;
	}
	(void)r1_smc(RST_PSCI_SYSTEM_RESET);
	for (;;) {
		__asm__ volatile("wfi");
	}
}

int
gta4l_reset_recovery(void)
{
	if (!__atomic_load_n(&r1_ready, __ATOMIC_ACQUIRE)) {
		kprintf("GTA4L-R1 usb unavailable\n");
		gta4l_log_flush_now();
		return 0;
	}
	kprintf("GTA4L-R1 usb-command\n");
	gta4l_log_flush_now();
	r1_fire_recovery();
	return 1;
}

int
gta4l_reset_recovery_pending(void)
{
	if (!__atomic_load_n(&r1_ready, __ATOMIC_ACQUIRE)) {
		return 0;
	}
	if (!__atomic_load_n(&r1_auto_boot_off_seen, __ATOMIC_ACQUIRE) &&
	    r1_auto_boot_off()) {
		__atomic_store_n(&r1_auto_boot_off_seen, 1, __ATOMIC_RELEASE);
		kprintf("GTA4L-R1 enter-recovery\n");
		gta4l_log_flush_now();
	}
	return __atomic_load_n(&r1_auto_boot_off_seen, __ATOMIC_ACQUIRE);
}

static void __attribute__((noreturn))
r1_thread(void *arg, wait_result_t wait_result)
{
	(void)arg;
	(void)wait_result;
	for (;;) {
		uint64_t now_ns = 0;
		uint32_t hid = gta4l_buttons_state[2];
		uint32_t keys = 0;

		absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
		if (hid & GTA4L_BUTTONS_HID_POWER) {
			keys |= GTA4L_RESET_KEY_POWER;
		}
		if (hid & GTA4L_BUTTONS_HID_VOLDOWN) {
			keys |= GTA4L_RESET_KEY_VOLDOWN;
		}
		if (hid & GTA4L_BUTTONS_HID_VOLUP) {
			keys |= GTA4L_RESET_KEY_VOLUP;
		}
		if (gta4l_reset_step(&r1_sm, keys, now_ns)) {
			r1_fire_recovery();
		}
		if (!__atomic_load_n(&r1_auto_boot_off_seen, __ATOMIC_ACQUIRE) &&
		    r1_auto_boot_off()) {
			__atomic_store_n(&r1_auto_boot_off_seen, 1,
			    __ATOMIC_RELEASE);
			kprintf("GTA4L-R1 auto-boot off\n");
			gta4l_log_flush_now();
		}
		IOSleep(GTA4L_RESET_POLL_MS);
	}
}

void
gta4l_reset_start(void)
{
	int enabled = 1;
	thread_t thread;

	if (r1_started) {
		return;
	}
	if (PE_parse_boot_argn(GTA4L_RESET_ARG, &enabled, sizeof(enabled)) &&
	    enabled == 0) {
		return;
	}
	r1_started = 1;
	(void)r1_spmi_open(&r1);
	r1.imem = (uintptr_t)ml_io_map_unmappable(RST_IMEM_BASE,
	    RST_IMEM_SIZE, 7);
	{
		int (*expected)(unsigned int) = (int (*)(unsigned int))0;

		if (!__atomic_compare_exchange_n(&PE_halt_restart,
		    &expected, r1_halt_restart, 0, __ATOMIC_ACQ_REL,
		    __ATOMIC_ACQUIRE)) {
			kprintf("GTA4L-R1 install-busy\n");
			gta4l_log_flush_now();
			return;
		}
	}
	kprintf("GTA4L-R1 start pon=%u wr=%d gen2=%d imem=%d\n",
	    (unsigned)r1.pon_apid, r1.wr_ready, r1.gen2, r1.imem != 0u);
	gta4l_log_flush_now();
	if (kernel_thread_start(r1_thread, 0, &thread) != KERN_SUCCESS) {
		kprintf("GTA4L-R1 thread=0\n");
		gta4l_log_flush_now();
		return;
	}
	thread_deallocate(thread);
	__atomic_store_n(&r1_ready, 1, __ATOMIC_RELEASE);
}
