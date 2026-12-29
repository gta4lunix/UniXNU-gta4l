// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// gta4l board glue for the Himax HX83102E in-cell TDDI. See
// Gta4lHimaxTouch.h for the stages and the boot arguments, and
// docs/himax-hx83102e-protocol.md for the controller sequence.

#include <sys/types.h>
#include <pexpert/pexpert.h>
#include <kern/debug.h>
#include <kern/thread.h>
#include <machine/machine_routines.h>
#include <string.h>

#include "GeniSpi.h"
#include "HimaxTddiTouch.h"
#include "Gta4lHimaxTouch.h"

/* The firmware is generated from the hash-checked vendor blob by
 * scripts/build-gta4l-himax-touch.py; it is never tracked. */
#include "Gta4lHimaxPanels.h"

int gta4l_novatek_probe_line(char *out, unsigned int size);
int gta4l_novatek_run(void);

struct gta4l_himax_state gta4l_himax;

#define GTA4L_GCC_VOTE_PHYS 0x01479000u
/* GCC + 0x1F000 is the QUPv3 wrap0 CBCR/RCG page. T1b used 0x0015F000,
 * which is not part of GCC (base 0x01400000); that first branch read is
 * the prime suspect for the T1b hang. */
#define GTA4L_GCC_BRANCH_PHYS 0x0141F000u
#define GTA4L_GCC_BRANCH_SIZE 0x1000u
/* geniqup@4ac0000 is the QUP wrapper; 0x04a00000 is the GPI DMA page. */
#define GTA4L_QUP_WRAP_PHYS 0x04AC0000u
#define GTA4L_QUP_WRAP_SIZE 0x2000u
#define GTA4L_QUP_SE0_PHYS 0x04A80000u
#define GTA4L_QUP_SE0_SIZE 0x4000u
/* GPIO 0-3 and 80 live in the west tile, GPIO 31 in the east tile. */
#define GTA4L_TLMM_WEST_PHYS 0x00500000u
#define GTA4L_TLMM_WEST_SIZE 0x00060000u
#define GTA4L_TLMM_EAST_PHYS 0x00D00000u
#define GTA4L_TLMM_EAST_SIZE 0x00020000u

#define GTA4L_GCC_VOTE_OFF 0x00Cu
#define GTA4L_GCC_GPLL0_OFF 0x000u
/* Offsets inside the 0x1F000 page, from gcc-sm6115.c clk_branch entries. */
#define GTA4L_GCC_HALT_M_AHB 0x004u
#define GTA4L_GCC_HALT_S_AHB 0x008u
#define GTA4L_GCC_HALT_CORE 0x00Cu
#define GTA4L_GCC_HALT_CORE_2X 0x014u
#define GTA4L_GCC_HALT_SE0 0x144u
#define GTA4L_GCC_RCG_CMD 0x148u
#define GTA4L_GCC_RCG_CFG 0x14Cu
/* CBCR bits shared by every clk_branch2: CLK_OFF is bit 31, not bit 0. */
#define GTA4L_GCC_CBCR_CLK_OFF (1u << 31)
#define GTA4L_GCC_CBCR_NOC_FSM_MASK (7u << 28)
#define GTA4L_GCC_CBCR_FSM_ON (1u << 29)
#define GTA4L_GCC_CBCR_HWCG (1u << 1)
#define GTA4L_GCC_VOTE_M_AHB (1u << 6)
#define GTA4L_GCC_VOTE_S_AHB (1u << 7)
#define GTA4L_GCC_VOTE_CORE (1u << 8)
#define GTA4L_GCC_VOTE_CORE_2X (1u << 9)
#define GTA4L_GCC_VOTE_SE0 (1u << 10)

#define GTA4L_TLMM_CTL(pin) (0x1000u * (pin))
#define GTA4L_TLMM_IO(pin) ((0x1000u * (pin)) + 0x4u)
#define GTA4L_TLMM_INTR_CFG(pin) ((0x1000u * (pin)) + 0x8u)
#define GTA4L_TLMM_INTR_STATUS(pin) ((0x1000u * (pin)) + 0xCu)
#define GTA4L_TLMM_CTL_MUX_GPIO 0x000u
#define GTA4L_TLMM_CTL_MUX_QUP0 0x004u
#define GTA4L_TLMM_CTL_PULL_UP 0x003u
#define GTA4L_TLMM_CTL_OE (1u << 9)
#define GTA4L_TLMM_INTR_ENABLE 0x001u
/* SM6115 TLMM (pinctrl-sm6115.c): enable bit 0, status bit 0, polarity
 * bit 1, 2-bit detection at bit 2, raw status at bit 4, KPSS target 3 at
 * bit 5. Falling edge is detection 2 with the polarity bit set. Raw status
 * latches an edge without forwarding it to the GIC, which is what poll-only
 * mode needs. */
#define GTA4L_TLMM_INTR_RAW_STATUS (1u << 4)
#define GTA4L_TLMM_INTR_POLARITY_HIGH (1u << 1)
#define GTA4L_TLMM_INTR_DETECT_FALLING (2u << 2)
#define GTA4L_TLMM_INTR_TARGET_KPSS (3u << 5)
#define GTA4L_TLMM_INTR_EDGE_FALLING \
	(GTA4L_TLMM_INTR_RAW_STATUS | GTA4L_TLMM_INTR_DETECT_FALLING | \
	GTA4L_TLMM_INTR_POLARITY_HIGH | GTA4L_TLMM_INTR_TARGET_KPSS)

#define GTA4L_TOUCH_RESET_GPIO 31u
#define GTA4L_TOUCH_IRQ_GPIO 80u
#define GTA4L_TOUCH_RESET_LOW_MS 20u
#define GTA4L_TOUCH_RESET_HIGH_MS 50u
/* The DT summary line is GIC_SPI 227; ArmCpu wants the architectural INTID. */
#define GTA4L_TLMM_SUMMARY_INTID 259u
/* Short waits are capped so a frozen generic counter fails the probe. */
#define GTA4L_HIMAX_SPIN_LIMIT 200000u
#define GTA4L_TOUCH_SPI_HZ 10000000u
#define GTA4L_TOUCH_SCLK_HZ 19200000u
#define GTA4L_TOUCH_EVENT_MS 56u
#define GTA4L_TOUCH_EVENT_DRAIN 72u
#define GTA4L_TOUCH_POLL_MS 8u

struct gta4l_panel {
	const char *token;
	const char *firmware;
	const unsigned char *blob;
	unsigned int size;
	unsigned int x_max;
	unsigned int y_max;
	uint32_t fw_version;
	uint32_t cid_version;
	uint32_t panel_version;
	const char *customer;
};

#define GTA4L_PANEL_ENTRY(...) { __VA_ARGS__ },
static const struct gta4l_panel gta4l_panels[] = {
	GTA4L_PANELS(GTA4L_PANEL_ENTRY)
};
#undef GTA4L_PANEL_ENTRY
static const unsigned int gta4l_panel_count =
    (unsigned int)(sizeof(gta4l_panels) / sizeof(gta4l_panels[0]));

static vm_offset_t gta4l_gcc_vote;
static vm_offset_t gta4l_gcc_branch;
static vm_offset_t gta4l_tlmm;
static vm_offset_t gta4l_tlmm_east;
static vm_offset_t gta4l_se0;
static vm_offset_t gta4l_qup_wrap;
static struct geni_spi gta4l_spi;
static struct himax_bus gta4l_bus;
static struct himax_upload_result gta4l_upload;
static const struct gta4l_panel *gta4l_panel;
static struct gta4l_panel gta4l_panel_active;
static uint8_t gta4l_cfg[HIMAX_CFG_MAX];
/* One chip-select window for every write: function, register, optional AHB
 * address and payload. Only the probe/upload thread writes, so one frame is
 * enough; the event thread is read-only. */
#define GTA4L_HIMAX_FRAME_MAX (HIMAX_MAX_WRITE + 6u)
static uint8_t gta4l_himax_frame[GTA4L_HIMAX_FRAME_MAX];
static uint8_t gta4l_event[HIMAX_TOUCH_INFO_LEN];
static uint8_t gta4l_event_drain[GTA4L_TOUCH_EVENT_DRAIN];
static volatile uint32_t gta4l_events_lock;
static volatile uint32_t gta4l_poll_run;
static volatile uint32_t gta4l_delay_fault;
static uint32_t gta4l_touch_enabled;
static uint32_t gta4l_touch_poll;
static uint32_t gta4l_touch_hid;
static uint32_t gta4l_touch_reset_gpio;
static uint32_t gta4l_touch_mode = 3u;
static uint32_t gta4l_touch_last_count;
static uint32_t gta4l_touch_next_id;
static thread_t gta4l_poll_thread;

/* Optional HID consumer. The symbols live in ShengHidInput; a kernel without
 * it links them as zero and the producer stays off. */
extern int armcpu_spi_attach(uint32_t intid, int edge,
    void (*handler)(void *), void *context, uint32_t *readback,
    uint64_t *router);

/* Weak fallbacks: a kernel without ShengHidInput still links, and a kernel
 * that force-loads ShengHidInput overrides these definitions. The T1 payload
 * keeps gta4l-touch-hid=0, so nothing is published. */
volatile uint32_t native_touch_seq __attribute__((weak));
volatile uint32_t native_touch_count __attribute__((weak));
volatile int native_touch_ids[12] __attribute__((weak));
volatile int native_touch_xs[12] __attribute__((weak));
volatile int native_touch_ys[12] __attribute__((weak));
volatile uint32_t native_touch_hid_reports __attribute__((weak));

/* ShengHidInput's NativeHidInput registers here when it starts. The board
 * only queues a notification; the event service fires it after releasing the
 * hardware lock so the consumer's work-loop action cannot recurse into the
 * poll path. */
static void (*gta4l_touch_sink)(void *);
static void *gta4l_touch_sink_ctx;
static volatile uint32_t gta4l_touch_pending;

void
native_touch_set_sink(void (*sink)(void *), void *context)
{
	gta4l_touch_sink = sink;
	gta4l_touch_sink_ctx = context;
}

static void
gta4l_himax_notify(void)
{
	void (*sink)(void *);

	if (__atomic_exchange_n(&gta4l_touch_pending, 0u,
	    __ATOMIC_ACQ_REL) == 0u) {
		return;
	}
	sink = gta4l_touch_sink;
	if (sink != NULL) {
		sink(gta4l_touch_sink_ctx);
	}
}

/* The Novatek path publishes through the same weak ring; it only needs the
 * out-of-lock notification. */
void
gta4l_touch_notify(void)
{
	gta4l_touch_pending = 1u;
	gta4l_himax_notify();
}

/* Board HID probe state (Gta4lHidProbe.cpp). */
extern void gta4l_hid_start(void);
/* Board copy of the touch-firmware container (Gta4lEmmcBlock.cpp). */
extern int gta4l_emmc_touch_firmware(const char *name,
    const uint8_t **blob, uint32_t *bytes);
extern int gta4l_emmc_touch_firmware_panel(char *out, size_t size);
extern volatile int gta4l_hid_state[8];
extern volatile uint32_t gta4l_hid_driver;
extern volatile uint32_t native_hid_input_events[8];
extern volatile int native_hid_input_results[8];

static uint32_t
gta4l_himax_read32(vm_offset_t base, uint32_t offset)
{
	return *(volatile uint32_t *)(base + offset);
}

static void
gta4l_himax_write32(vm_offset_t base, uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)(base + offset) = value;
}

extern void IOSleep(unsigned int milliseconds);
extern void IOLog(const char *format, ...);
extern int snprintf(char *string, size_t size, const char *format, ...);
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern thread_t current_thread(void);
extern void thread_terminate(thread_t thread);
extern void thread_soft_bind_cluster_type(thread_t thread, char cluster_type) __attribute__((weak));

static uint64_t
gta4l_himax_counter(void)
{
	uint64_t value;

	__asm__ volatile("mrs %0, cntvct_el0" : "=r"(value));
	return value;
}

static uint64_t
gta4l_himax_counter_hz(void)
{
	uint64_t value;

	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(value));
	return value;
}

/* Protocol delays run in a kernel thread, so millisecond waits sleep instead
 * of spinning. The short GENI poll delay stays a bounded spin: a frozen
 * counter must fail the transfer rather than hang the probe thread. */
static void
gta4l_himax_delay(void *context, uint32_t microseconds)
{
	uint64_t hz;
	uint64_t ticks;
	uint64_t start;
	uint32_t spins;

	(void)context;
	if (microseconds >= 1000u) {
		IOSleep((microseconds + 999u) / 1000u);
		return;
	}
	hz = gta4l_himax_counter_hz();
	if (hz == 0u) {
		hz = GTA4L_TOUCH_SCLK_HZ;
	}
	ticks = (((uint64_t)microseconds * hz) + 999999u) / 1000000u;
	start = gta4l_himax_counter();
	for (spins = 0; spins < GTA4L_HIMAX_SPIN_LIMIT; spins++) {
		if ((gta4l_himax_counter() - start) >= ticks) {
			return;
		}
	}
	gta4l_delay_fault = 1u;
}

static uint32_t
gta4l_himax_wrap_read(void *context, uint32_t reg)
{
	(void)context;
	return gta4l_himax_read32(gta4l_qup_wrap, reg);
}

static uint32_t
gta4l_himax_geni_read(void *context, uint32_t reg)
{
	(void)context;
	return gta4l_himax_read32(gta4l_se0, reg);
}

static void
gta4l_himax_geni_write(void *context, uint32_t reg, uint32_t value)
{
	(void)context;
	gta4l_himax_write32(gta4l_se0, reg, value);
}

static int gta4l_geni_failure_logged;

static void
gta4l_himax_record_geni_failure(const uint8_t *tx, const uint8_t *rx,
    uint32_t len, int result)
{
	gta4l_himax.geni_irq = gta4l_spi.snap_irq;
	gta4l_himax.geni_status = gta4l_spi.snap_status;
	gta4l_himax.geni_snap = (gta4l_spi.snap_valid != 0) ? 1u : 0u;
	if ((gta4l_geni_failure_logged == 0) && (gta4l_spi.snap_valid != 0)) {
		gta4l_geni_failure_logged = 1;
		IOLog("GTA4L-HIMAX: spi fail tx=%u rx=%u len=%u rc=%d "
		    "irq=%08x st=%08x txfs=%08x rxfs=%08x rcg=%08x/%08x "
		    "mc=%08x cc=%08x/%08x tr=%u/%u\n",
		    (tx != NULL) ? 1u : 0u, (rx != NULL) ? 1u : 0u,
		    (unsigned int)len, result,
		    (unsigned int)gta4l_spi.snap_irq,
		    (unsigned int)gta4l_spi.snap_status,
		    (unsigned int)gta4l_spi.snap_txfs,
		    (unsigned int)gta4l_spi.snap_rxfs,
		    (unsigned int)gta4l_himax.rcg_cfg,
		    (unsigned int)gta4l_himax.rcg_cmd,
		    (unsigned int)gta4l_himax.main_crc,
		    (unsigned int)gta4l_himax.cfg_crc_sw,
		    (unsigned int)gta4l_himax.cfg_crc_hw,
		    (unsigned int)gta4l_himax.main_tries,
		    (unsigned int)gta4l_himax.cfg_tries);
	}
}

static int
gta4l_himax_spi_transfer(const uint8_t *tx, uint8_t *rx, uint32_t len,
    int keep_cs)
{
	int result;

	if (gta4l_delay_fault != 0u) {
		return GENI_ERR_TIMEOUT;
	}
	gta4l_spi.snap_valid = 0;
	result = geni_spi_transfer(&gta4l_spi, tx, rx, len, keep_cs);
	if (gta4l_delay_fault != 0u) {
		gta4l_himax_record_geni_failure(tx, rx, len,
		    GENI_ERR_TIMEOUT);
		return GENI_ERR_TIMEOUT;
	}
	if (result != 0) {
		gta4l_himax_record_geni_failure(tx, rx, len, result);
	}
	return result;
}

static int
gta4l_himax_write_reg(void *context, uint8_t reg, const uint8_t *data,
    uint32_t len)
{
	(void)context;
	if ((data == NULL) || (len == 0u) || (len > HIMAX_MAX_WRITE)) {
		return HIMAX_ERR_PARAM;
	}
	gta4l_himax_frame[0] = HIMAX_SPI_WRITE;
	gta4l_himax_frame[1] = reg;
	memcpy(&gta4l_himax_frame[2], data, len);
	if (gta4l_himax_spi_transfer(gta4l_himax_frame, NULL, len + 2u,
	    0) != 0) {
		return HIMAX_ERR_IO;
	}
	return 0;
}

static int
gta4l_himax_write_addr(void *context, uint8_t reg, uint32_t addr,
    const uint8_t *data, uint32_t len)
{
	(void)context;
	if ((len > HIMAX_MAX_WRITE) || ((len != 0u) && (data == NULL))) {
		return HIMAX_ERR_PARAM;
	}
	gta4l_himax_frame[0] = HIMAX_SPI_WRITE;
	gta4l_himax_frame[1] = reg;
	gta4l_himax_frame[2] = (uint8_t)addr;
	gta4l_himax_frame[3] = (uint8_t)(addr >> 8);
	gta4l_himax_frame[4] = (uint8_t)(addr >> 16);
	gta4l_himax_frame[5] = (uint8_t)(addr >> 24);
	if (len != 0u) {
		memcpy(&gta4l_himax_frame[6], data, len);
	}
	if (gta4l_himax_spi_transfer(gta4l_himax_frame, NULL, len + 6u,
	    0) != 0) {
		return HIMAX_ERR_IO;
	}
	return 0;
}

static int
gta4l_himax_write_read(void *context, const uint8_t *tx, uint32_t txlen,
    uint8_t *rx, uint32_t rxlen)
{
	(void)context;
	if (gta4l_himax_spi_transfer(tx, NULL, txlen, 1) != 0) {
		return HIMAX_ERR_IO;
	}
	if (gta4l_himax_spi_transfer(NULL, rx, rxlen, 0) != 0) {
		return HIMAX_ERR_IO;
	}
	return 0;
}

static void
gta4l_himax_reset_pin(void *context)
{
	(void)context;
	/* GPIO 31 is in the east tile. Latch the deasserted level before OE
	 * so enabling the output cannot glitch the reset line low. */
	gta4l_himax_write32(gta4l_tlmm_east,
	    GTA4L_TLMM_IO(GTA4L_TOUCH_RESET_GPIO), 2u);
	gta4l_himax_write32(gta4l_tlmm_east,
	    GTA4L_TLMM_CTL(GTA4L_TOUCH_RESET_GPIO),
	    GTA4L_TLMM_CTL_MUX_GPIO | GTA4L_TLMM_CTL_OE);
	gta4l_himax_write32(gta4l_tlmm_east,
	    GTA4L_TLMM_IO(GTA4L_TOUCH_RESET_GPIO), 0u);
	IOSleep(GTA4L_TOUCH_RESET_LOW_MS);
	gta4l_himax_write32(gta4l_tlmm_east,
	    GTA4L_TLMM_IO(GTA4L_TOUCH_RESET_GPIO), 2u);
	IOSleep(GTA4L_TOUCH_RESET_HIGH_MS);
}

static const struct himax_io gta4l_io = {
	NULL,
	gta4l_himax_write_reg,
	gta4l_himax_write_addr,
	gta4l_himax_write_read,
	gta4l_himax_delay,
	gta4l_himax_reset_pin
};

static int
gta4l_himax_contains(const char *haystack, const char *needle)
{
	const char *left;
	const char *right;

	if ((haystack == NULL) || (needle == NULL)) {
		return 0;
	}
	for (; *haystack != 0; haystack++) {
		left = haystack;
		right = needle;
		while ((*right != 0) && (*left == *right)) {
			left++;
			right++;
		}
		if (*right == 0) {
			return 1;
		}
	}
	return 0;
}

static uint32_t
gta4l_himax_panel_select(uint32_t *is_default)
{
	char name[32];
	const char *arguments;
	unsigned int index;

	*is_default = 0u;
	if (PE_parse_boot_argn(GTA4L_HIMAX_PANEL_ARG, name, sizeof(name))) {
		for (index = 0; index <
		    (sizeof(gta4l_panels) / sizeof(gta4l_panels[0])); index++) {
			if (strcmp(name, gta4l_panels[index].token) == 0) {
				return index;
			}
		}
		return (uint32_t)-1;
	}
	arguments = PE_boot_args();
	if (arguments != NULL) {
		for (index = 0; index <
		    (sizeof(gta4l_panels) / sizeof(gta4l_panels[0])); index++) {
			if (gta4l_himax_contains(arguments,
			    gta4l_panels[index].token) != 0) {
				return index;
			}
		}
	}
	/* The T1 payload may not carry the bootloader panel name yet; the
	 * fitted panel is the one whose metadata TWRP reported. */
	*is_default = 1u;
	for (index = 0; index < gta4l_panel_count; index++) {
		if (strcmp("djn_jdi", gta4l_panels[index].token) == 0) {
			return index;
		}
	}
	return 0;
}

/* clk_branch2 enable check: CLK_OFF clear, or the NoC FSM reports on.
 * M-AHB and S-AHB are also hardware-gated (BRANCH_HALT_VOTED + hwcg); Linux
 * skips the halt check for those when the hwcg bit is set. */
static uint32_t
gta4l_himax_branch_off(uint32_t value, uint32_t hwcg_aware)
{
	if ((hwcg_aware != 0u) && ((value & GTA4L_GCC_CBCR_HWCG) != 0u)) {
		return 0u;
	}
	if ((value & GTA4L_GCC_CBCR_CLK_OFF) == 0u) {
		return 0u;
	}
	if ((value & GTA4L_GCC_CBCR_NOC_FSM_MASK) ==
	    GTA4L_GCC_CBCR_FSM_ON) {
		return 0u;
	}
	return 1u;
}

static int
gta4l_himax_vote_clocks(void)
{
	uint32_t expected;
	uint32_t halt = 0u;
	uint32_t readback;
	uint32_t vote;
	uint32_t retry;

	/* No QUP register is read here: the SE snapshot is taken only after
	 * this gate. -102 is the last step before the first GCC read. */
	gta4l_himax.error = GTA4L_HIMAX_PROGRESS_SNAPSHOT;
	gta4l_himax.rcg_cfg = gta4l_himax_read32(gta4l_gcc_branch,
	    GTA4L_GCC_RCG_CFG);
	gta4l_himax.rcg_cmd = gta4l_himax_read32(gta4l_gcc_branch,
	    GTA4L_GCC_RCG_CMD);
	vote = gta4l_himax_read32(gta4l_gcc_vote, GTA4L_GCC_VOTE_OFF);
	expected = vote | GTA4L_GCC_VOTE_M_AHB | GTA4L_GCC_VOTE_S_AHB |
	    GTA4L_GCC_VOTE_CORE | GTA4L_GCC_VOTE_CORE_2X |
	    GTA4L_GCC_VOTE_SE0;

	gta4l_himax.error = GTA4L_HIMAX_PROGRESS_VOTE;
	gta4l_himax_write32(gta4l_gcc_vote, GTA4L_GCC_VOTE_OFF, expected);
	gta4l_himax_write32(gta4l_gcc_vote, GTA4L_GCC_GPLL0_OFF,
	    gta4l_himax_read32(gta4l_gcc_vote, GTA4L_GCC_GPLL0_OFF) | 1u);

	gta4l_himax.error = GTA4L_HIMAX_PROGRESS_HALT;
	for (retry = 0; retry < 100u; retry++) {
		halt = 0u;
		if (gta4l_himax_branch_off(gta4l_himax_read32(
		    gta4l_gcc_branch, GTA4L_GCC_HALT_CORE_2X), 0u) != 0u) {
			halt |= 1u;
		}
		if (gta4l_himax_branch_off(gta4l_himax_read32(
		    gta4l_gcc_branch, GTA4L_GCC_HALT_CORE), 0u) != 0u) {
			halt |= 2u;
		}
		if (gta4l_himax_branch_off(gta4l_himax_read32(
		    gta4l_gcc_branch, GTA4L_GCC_HALT_M_AHB), 1u) != 0u) {
			halt |= 4u;
		}
		if (gta4l_himax_branch_off(gta4l_himax_read32(
		    gta4l_gcc_branch, GTA4L_GCC_HALT_S_AHB), 1u) != 0u) {
			halt |= 8u;
		}
		if (gta4l_himax_branch_off(gta4l_himax_read32(
		    gta4l_gcc_branch, GTA4L_GCC_HALT_SE0), 0u) != 0u) {
			halt |= 16u;
		}
		readback = gta4l_himax_read32(gta4l_gcc_vote,
		    GTA4L_GCC_VOTE_OFF);
		if ((readback & expected) != expected) {
			halt |= GTA4L_HIMAX_HALT_VOTE_MISSING;
		}
		gta4l_himax.halt_mask = halt;
		if (halt == 0u) {
			gta4l_himax.error = 0;
			return 0;
		}
		gta4l_himax_delay(NULL, 100u);
	}
	return -1;
}

/* Bootloader pin state, read before the first TLMM write. GPIO 31 low means
 * the touch block is still held in reset; GPIO 0-3 show whether the QUP
 * function survived handoff. */
static void
gta4l_himax_snapshot_pins(void)
{
	unsigned int pin;

	for (pin = 0u; pin < 4u; pin++) {
		gta4l_himax.pin_ctl[pin] =
		    gta4l_himax_read32(gta4l_tlmm, GTA4L_TLMM_CTL(pin));
		gta4l_himax.pin_io[pin] =
		    gta4l_himax_read32(gta4l_tlmm, GTA4L_TLMM_IO(pin));
	}
	gta4l_himax.pin_ctl[4] = gta4l_himax_read32(gta4l_tlmm_east,
	    GTA4L_TLMM_CTL(GTA4L_TOUCH_RESET_GPIO));
	gta4l_himax.pin_io[4] = gta4l_himax_read32(gta4l_tlmm_east,
	    GTA4L_TLMM_IO(GTA4L_TOUCH_RESET_GPIO));
	gta4l_himax.pin_ctl[5] = gta4l_himax_read32(gta4l_tlmm,
	    GTA4L_TLMM_CTL(GTA4L_TOUCH_IRQ_GPIO));
	gta4l_himax.pin_io[5] = gta4l_himax_read32(gta4l_tlmm,
	    GTA4L_TLMM_IO(GTA4L_TOUCH_IRQ_GPIO));
}

static void
gta4l_himax_pins_init(void)
{
	unsigned int pin;

	/* GPIO 0..3: QUP0 function, pull-up, 2 mA. */
	for (pin = 0u; pin < 4u; pin++) {
		gta4l_himax_write32(gta4l_tlmm, GTA4L_TLMM_CTL(pin),
		    GTA4L_TLMM_CTL_MUX_QUP0 | GTA4L_TLMM_CTL_PULL_UP);
	}
	/* IRQ line: GPIO input pull-up. The interrupt itself stays masked
	 * until the opted-in IRQ path configures it. */
	gta4l_himax_write32(gta4l_tlmm,
	    GTA4L_TLMM_CTL(GTA4L_TOUCH_IRQ_GPIO),
	    GTA4L_TLMM_CTL_MUX_GPIO | GTA4L_TLMM_CTL_PULL_UP);
	/* GPIO 31 is not touched here: the pulse is opt-in and has its own
	 * stage, because a TDDI reset can blank the panel. */
}

/* Only the opted-in interrupt path calls this; T1 polls and uses the latch.
 * A falling edge matches the vendor and Arch drivers, which override the
 * DT's level-low flag. The status acknowledge is a zero write
 * (intr_ack_high=0). */
static void
gta4l_himax_irq_init(void)
{
	gta4l_himax_write32(gta4l_tlmm,
	    GTA4L_TLMM_INTR_CFG(GTA4L_TOUCH_IRQ_GPIO),
	    GTA4L_TLMM_INTR_ENABLE | GTA4L_TLMM_INTR_EDGE_FALLING);
	gta4l_himax_write32(gta4l_tlmm,
	    GTA4L_TLMM_INTR_STATUS(GTA4L_TOUCH_IRQ_GPIO), 0u);
}

/* Poll-only: latch each falling edge in the raw status bit without enabling
 * forwarding to the GIC. The poller reads and clears the latch, so a pulse
 * shorter than one poll period is not lost. */
static void
gta4l_himax_irq_latch_init(void)
{
	gta4l_himax_write32(gta4l_tlmm,
	    GTA4L_TLMM_INTR_CFG(GTA4L_TOUCH_IRQ_GPIO),
	    GTA4L_TLMM_INTR_EDGE_FALLING);
	gta4l_himax_write32(gta4l_tlmm,
	    GTA4L_TLMM_INTR_STATUS(GTA4L_TOUCH_IRQ_GPIO), 0u);
}

static int
gta4l_himax_spi_init(void)
{
	int result;

	gta4l_spi.se.ctx = NULL;
	gta4l_spi.se.rd = gta4l_himax_geni_read;
	gta4l_spi.se.wr = gta4l_himax_geni_write;
	gta4l_spi.se.delay_us = gta4l_himax_delay;
	gta4l_spi.wrapper.ctx = NULL;
	gta4l_spi.wrapper.rd = gta4l_himax_wrap_read;
	gta4l_spi.wrapper.wr = NULL;
	gta4l_spi.wrapper.delay_us = NULL;
	gta4l_spi.poll_limit = 100000u;
	/* Poll-only: the engine's interrupt outputs stay off and the board
	 * poll thread drains the controller. */
	gta4l_spi.poll_only = (gta4l_touch_poll != 0u) ? 1 : 0;
	result = geni_spi_read_info(&gta4l_spi);
	if ((result != 0) || (gta4l_delay_fault != 0u)) {
		return (gta4l_delay_fault != 0u) ? GENI_ERR_TIMEOUT : result;
	}
	result = geni_spi_init(&gta4l_spi);
	if (result != 0) {
		/* The Android bootloader may leave the FIFO interface marked
		 * disabled while the FIFO itself is usable. Try it once and
		 * record the outcome. */
		gta4l_spi.allow_fifo_disabled = 1;
		result = geni_spi_init(&gta4l_spi);
		if (result != 0) {
			return result;
		}
	}
	if (gta4l_delay_fault != 0u) {
		return GENI_ERR_TIMEOUT;
	}
	result = geni_spi_setup(&gta4l_spi, gta4l_touch_mode, 0);
	if ((result != 0) || (gta4l_delay_fault != 0u)) {
		return (gta4l_delay_fault != 0u) ? GENI_ERR_TIMEOUT : result;
	}
	result = geni_spi_set_clock(&gta4l_spi, GTA4L_TOUCH_SPI_HZ,
	    GTA4L_TOUCH_SCLK_HZ, 0);
	if ((result != 0) || (gta4l_delay_fault != 0u)) {
		return (gta4l_delay_fault != 0u) ? GENI_ERR_TIMEOUT : result;
	}
	gta4l_himax.clock_hz = GTA4L_TOUCH_SPI_HZ / 1000u;
	gta4l_himax.error = 0;
	return 0;
}

/* Internal SPI loopback: proves the SE's TX/RX path without the chip. The
 * four bytes go out on MOSI as an unrecognised command, so the controller
 * ignores them. Printing only. */
static void
gta4l_himax_loopback(void)
{
	static const uint8_t tx[4] = { 0xA5u, 0x5Au, 0x3Cu, 0xC3u };
	uint8_t rx[4] = { 0u, 0u, 0u, 0u };
	uint32_t saved;
	int result;

	saved = gta4l_himax_read32(gta4l_se0, SE_SPI_LOOPBACK);
	gta4l_himax_write32(gta4l_se0, SE_SPI_LOOPBACK, saved | 1u);
	result = geni_spi_transfer(&gta4l_spi, tx, rx, sizeof(tx), 0);
	gta4l_himax_write32(gta4l_se0, SE_SPI_LOOPBACK, saved);
	gta4l_himax.loopback_rx = ((uint32_t)rx[0] << 24) |
	    ((uint32_t)rx[1] << 16) | ((uint32_t)rx[2] << 8) | rx[3];
	gta4l_himax.loopback_ok = ((result == 0) &&
	    (memcmp(tx, rx, sizeof(tx)) == 0)) ? 1u : 0u;
}

static int
gta4l_himax_id_matches(const uint8_t id[4])
{
	return (id[3] == 0x83u) && (id[2] == 0x10u) && (id[1] == 0x2Eu);
}

static void
gta4l_himax_record_id(const uint8_t id[4])
{
	gta4l_himax.id[0] = id[0];
	gta4l_himax.id[1] = id[1];
	gta4l_himax.id[2] = id[2];
	gta4l_himax.id[3] = id[3];
}

static void
gta4l_himax_capture_attempt(uint32_t index)
{
	if (index >= 3u) {
		return;
	}
	gta4l_himax.attempt[index].conti = gta4l_bus.conti_readback;
	gta4l_himax.attempt[index].incr4 = gta4l_bus.incr4_readback;
	gta4l_himax.attempt[index].first = gta4l_bus.safe_mode_first;
	gta4l_himax.attempt[index].last = gta4l_bus.safe_mode_last;
	gta4l_himax.attempt[index].tries = gta4l_bus.safe_mode_tries;
}

static int
gta4l_himax_identify(uint32_t *path)
{
	static const struct himax_safe_mode detect = {
		20000u, 0u, 16u, 10000u, 1u, 1u
	};
	uint8_t id[4];
	int result;

	/* p0: mode 3 (the vendor and Arch baseline), no reset. */
	result = himax_interface_on(&gta4l_bus);
	if (result == HIMAX_OK) {
		result = himax_safe_mode(&gta4l_bus, &detect, 0);
	}
	gta4l_himax_capture_attempt(0u);
	if (result == HIMAX_OK) {
		result = himax_id_read(&gta4l_bus, id);
		if (result != HIMAX_OK) {
			return result;
		}
		gta4l_himax_record_id(id);
		if (gta4l_himax_id_matches(id)) {
			*path = 0u;
			return HIMAX_OK;
		}
		/* Only after a live bus with a wrong ID. */
		/* Software reset, no GPIO. */
		*path = 1u;
		result = himax_system_reset(&gta4l_bus);
		if (result == HIMAX_OK) {
			result = himax_safe_mode(&gta4l_bus, &detect, 0);
			gta4l_himax_capture_attempt(1u);
			if (result == HIMAX_OK) {
				result = himax_id_read(&gta4l_bus, id);
				if (result != HIMAX_OK) {
					return result;
				}
				gta4l_himax_record_id(id);
				if (gta4l_himax_id_matches(id)) {
					*path = 1u;
					return HIMAX_OK;
				}
			}
		}
	}
	/* GPIO pulse last: a TDDI reset can blank the panel. T1e returned on
	 * the safe-mode timeout, so this path never ran even when the caller
	 * opted in. */
	if (gta4l_touch_reset_gpio == 0u) {
		return (result == HIMAX_OK) ? HIMAX_ERR_ID : result;
	}
	*path = 2u;
	gta4l_himax_reset_pin(NULL);
	result = himax_interface_on(&gta4l_bus);
	if (result == HIMAX_OK) {
		result = himax_safe_mode(&gta4l_bus, &detect, 0);
	}
	gta4l_himax_capture_attempt(2u);
	if (result != HIMAX_OK) {
		return result;
	}
	result = himax_id_read(&gta4l_bus, id);
	if (result != HIMAX_OK) {
		return result;
	}
	gta4l_himax_record_id(id);
	if (gta4l_himax_id_matches(id)) {
		*path = 2u;
		return HIMAX_OK;
	}
	return HIMAX_ERR_ID;
}

static void
gta4l_himax_publish(const struct himax_event *event)
{
	uint32_t seq;
	uint32_t index;

	if ((gta4l_touch_hid == 0u) || (&native_touch_seq == NULL) ||
	    (&native_touch_count == NULL) || (&native_touch_ids[0] == NULL) ||
	    (&native_touch_xs[0] == NULL) || (&native_touch_ys[0] == NULL)) {
		return;
	}
	seq = native_touch_seq;
	native_touch_seq = seq | 1u;
	__asm__ volatile("dmb ish" ::: "memory");
	for (index = 0; index < event->count; index++) {
		/* The HID consumer normalises with the sheng 3048x2032 axes.
		 * Publish the same 0..32767 values it would compute for the
		 * correct panel maxima; the physical slot stays the contact
		 * identifier so a surviving finger keeps its identity. */
		uint32_t x = event->x[index];
		uint32_t y = event->y[index];

		if ((x >= gta4l_panel->x_max) || (y >= gta4l_panel->y_max)) {
			continue;
		}
		native_touch_ids[index] = (int)event->slot[index];
		native_touch_xs[index] = (int)((x * 30479u) /
		    (gta4l_panel->x_max - 1u));
		native_touch_ys[index] = (int)((y * 20319u) /
		    (gta4l_panel->y_max - 1u));
	}
	native_touch_count = event->count;
	__asm__ volatile("dmb ish" ::: "memory");
	native_touch_seq = (seq + 2u) & ~1u;
	gta4l_himax.hid_reports++;
	gta4l_touch_pending = 1u;
}

static int
gta4l_himax_all_bytes(const uint8_t *raw, uint32_t len, uint8_t value)
{
	uint32_t index;

	for (index = 0; index < len; index++) {
		if (raw[index] != value) {
			return 0;
		}
	}
	return 1;
}

/* The vendor and Arch drivers treat these all-equal reports as exception
 * events, not touches. */
static int
gta4l_himax_exception(const uint8_t *raw)
{
	return gta4l_himax_all_bytes(raw, HIMAX_TOUCH_INFO_LEN, 0xEBu) ||
	    gta4l_himax_all_bytes(raw, HIMAX_TOUCH_INFO_LEN, 0xECu) ||
	    gta4l_himax_all_bytes(raw, HIMAX_TOUCH_INFO_LEN, 0xEDu) ||
	    gta4l_himax_all_bytes(raw, HIMAX_TOUCH_INFO_LEN, 0xEEu);
}

static void
gta4l_himax_handle_packet(uint32_t fallback)
{
	struct himax_event event;
	int result;

	result = himax_event_read(&gta4l_bus, gta4l_event,
	    GTA4L_TOUCH_EVENT_MS);
	gta4l_himax.read_count++;
	if (result != HIMAX_OK) {
		gta4l_himax.read_errors++;
		return;
	}
	gta4l_himax.last_hdr =
	    ((uint32_t)gta4l_event[HIMAX_POINT_CNT_POS] << 8) |
	    gta4l_event[HIMAX_TOUCH_INFO_LEN - 1u];
	if (gta4l_himax_all_bytes(gta4l_event, HIMAX_TOUCH_INFO_LEN, 0u)) {
		gta4l_himax.zero_reports++;
		return;
	}
	if (gta4l_himax_exception(gta4l_event)) {
		gta4l_himax.exception_count++;
		return;
	}
	result = himax_event_scan(gta4l_event, GTA4L_TOUCH_EVENT_MS,
	    gta4l_panel->x_max, gta4l_panel->y_max, &event);
	if (result == HIMAX_ERR_CRC) {
		gta4l_himax.checksum_fail++;
		return;
	}
	if (result != HIMAX_OK) {
		gta4l_himax.decode_errors++;
		return;
	}
	if ((event.raw != 0x0Fu) && (event.raw != 0x00u)) {
		gta4l_himax.raw_events++;
		(void)himax_event_read(&gta4l_bus, gta4l_event_drain,
		    GTA4L_TOUCH_EVENT_DRAIN);
		return;
	}
	if (fallback != 0u) {
		if (event.count != 0u) {
			gta4l_himax.fallback_reports++;
		}
	}
	gta4l_himax.event_count++;
	if (event.count != 0u) {
		if (gta4l_himax.last_count == 0u) {
			gta4l_himax.down_count++;
		}
		gta4l_himax.last_count = event.count;
		gta4l_himax.last_x = event.x[0];
		gta4l_himax.last_y = event.y[0];
		if (event.count > gta4l_himax.max_id) {
			gta4l_himax.max_id = event.count;
		}
	} else {
		if (gta4l_himax.last_count != 0u) {
			gta4l_himax.up_count++;
		}
		gta4l_himax.last_count = 0u;
	}
	if ((event.count > 0u) || (gta4l_himax.up_count != 0u)) {
		gta4l_himax_publish(&event);
	}
}

/* Return 1 when a report was read, 0 when there was nothing to do. */
static int
gta4l_himax_events_service(void)
{
	uint32_t status;
	uint32_t level;
	uint32_t loops;
	int serviced = 0;

	if (__atomic_exchange_n(&gta4l_events_lock, 1u,
	    __ATOMIC_ACQUIRE) != 0u) {
		return 0;
	}
	status = gta4l_himax_read32(gta4l_tlmm,
	    GTA4L_TLMM_INTR_STATUS(GTA4L_TOUCH_IRQ_GPIO));
	if ((status & 1u) != 0u) {
		gta4l_himax.edge_count++;
		/* This TLMM acknowledges a status bit with a zero write. */
		gta4l_himax_write32(gta4l_tlmm,
		    GTA4L_TLMM_INTR_STATUS(GTA4L_TOUCH_IRQ_GPIO), 0u);
	}
	/* SM6115 TLMM IO: bit 0 is the pad input, bit 1 the output latch
	 * (pinctrl-sm6115.c in_bit 0, out_bit 1). The line is active-low. */
	level = gta4l_himax_read32(gta4l_tlmm,
	    GTA4L_TLMM_IO(GTA4L_TOUCH_IRQ_GPIO));
	if ((level & 1u) == 0u) {
		gta4l_himax.low_samples++;
	}
	if (((status & 1u) == 0u) && ((level & 1u) != 0u)) {
		__atomic_store_n(&gta4l_events_lock, 0u, __ATOMIC_RELEASE);
		gta4l_himax_notify();
		return 0;
	}
	/* Bounded so a stuck line cannot spin the poller. */
	for (loops = 0u; loops < 4u; loops++) {
		gta4l_himax_handle_packet(0u);
		serviced = 1;
		status = gta4l_himax_read32(gta4l_tlmm,
		    GTA4L_TLMM_INTR_STATUS(GTA4L_TOUCH_IRQ_GPIO));
		if ((status & 1u) != 0u) {
			gta4l_himax.edge_count++;
			gta4l_himax_write32(gta4l_tlmm,
			    GTA4L_TLMM_INTR_STATUS(GTA4L_TOUCH_IRQ_GPIO),
			    0u);
			continue;
		}
		level = gta4l_himax_read32(gta4l_tlmm,
		    GTA4L_TLMM_IO(GTA4L_TOUCH_IRQ_GPIO));
		if ((level & 1u) != 0u) {
			break;
		}
		gta4l_himax.low_samples++;
	}
	__atomic_store_n(&gta4l_events_lock, 0u, __ATOMIC_RELEASE);
	gta4l_himax_notify();
	return serviced;
}

static void
gta4l_himax_irq(void *context)
{
	(void)context;
	gta4l_himax.irq_count++;
	(void)gta4l_himax_events_service();
}

static void
gta4l_himax_poll_thread(void *parameter, wait_result_t result)
{
	uint32_t idle = 0u;

	(void)parameter;
	(void)result;
	if (&thread_soft_bind_cluster_type) {
		thread_soft_bind_cluster_type(current_thread(), 'E');
	}
	while (gta4l_poll_run != 0u) {
		if (gta4l_himax_events_service() != 0) {
			idle = 0u;
		} else if (++idle >= 12u) {
			/* ~96 ms with no latch and no low line: read once to
			 * separate a missed INT from a silent controller. */
			idle = 0u;
			gta4l_himax_handle_packet(1u);
			gta4l_himax_notify();
		}
		gta4l_himax.poll_count++;
		if ((gta4l_himax.poll_count % 625u) == 0u) {
			IOLog("GTA4L-HIMAX: poll=%u ev=%u dn=%u up=%u "
			    "ln=%u/%u/%u hid=%u/%u/%d/%d\n",
			    (unsigned int)gta4l_himax.poll_count,
			    (unsigned int)gta4l_himax.event_count,
			    (unsigned int)gta4l_himax.down_count,
			    (unsigned int)gta4l_himax.up_count,
			    (unsigned int)gta4l_himax.last_count,
			    (unsigned int)gta4l_himax.last_x,
			    (unsigned int)gta4l_himax.last_y,
			    (unsigned int)gta4l_himax.hid_requested,
			    (unsigned int)gta4l_himax.hid_reports,
			    gta4l_hid_state[0], gta4l_hid_state[7]);
		}
		IOSleep(GTA4L_TOUCH_POLL_MS);
	}
	thread_terminate(current_thread());
}

static int
gta4l_himax_start_events(void)
{
	uint32_t readback = 0u;
	uint64_t router = 0u;
	kern_return_t started;
	int result = 0;

	/* Poll-only latches the falling edge in the TLMM raw status but never
	 * forwards it to the GIC. */
	if (gta4l_touch_poll == 0u) {
		gta4l_himax_irq_init();
		result = armcpu_spi_attach(GTA4L_TLMM_SUMMARY_INTID, 0,
		    gta4l_himax_irq, NULL, &readback, &router);
		if (result == 0) {
			gta4l_himax.irq_attached = 1u;
		} else {
			gta4l_touch_poll = 1u;
		}
	}
	if (gta4l_touch_poll != 0u) {
		gta4l_himax_irq_latch_init();
		gta4l_poll_run = 1u;
		started = kernel_thread_start(gta4l_himax_poll_thread, NULL,
		    &gta4l_poll_thread);
		if (started != KERN_SUCCESS) {
			gta4l_poll_run = 0u;
			return HIMAX_ERR_IO;
		}
	}
	return 0;
}

static int
gta4l_himax_read_info(uint32_t *panel, uint32_t *fw, uint32_t *cid,
    char customer[13], char project[13])
{
	uint8_t data[12];
	int result;

	result = himax_reg_read(&gta4l_bus, 0x10007004u, data, 4u);
	if (result != HIMAX_OK) {
		return result;
	}
	*panel = data[0];
	*fw = ((uint32_t)data[1] << 8) | data[2];
	result = himax_reg_read(&gta4l_bus, 0x10007000u, data, 4u);
	if (result != HIMAX_OK) {
		return result;
	}
	*cid = ((uint32_t)data[2] << 8) | data[3];
	result = himax_reg_read(&gta4l_bus, 0x10007008u, data, 12u);
	if (result != HIMAX_OK) {
		return result;
	}
	for (result = 0; result < 12; result++) {
		customer[result] = (char)data[result];
	}
	customer[12] = 0;
	result = himax_reg_read(&gta4l_bus, 0x10007014u, data, 12u);
	if (result != HIMAX_OK) {
		return result;
	}
	for (result = 0; result < 12; result++) {
		project[result] = (char)data[result];
	}
	project[12] = 0;
	return HIMAX_OK;
}

void
gta4l_himax_preflight(void)
{
	int value = 1;
	int parsed;

	parsed = PE_parse_boot_argn(GTA4L_HIMAX_ARG, &value, sizeof(value));
	if (parsed && (value != 1)) {
		IOLog("GTA4L-HIMAX: %s must be 1, touch stays off\n",
		    GTA4L_HIMAX_ARG);
		gta4l_touch_enabled = 0u;
		return;
	}
	gta4l_touch_enabled = 1u;
	value = (int)gta4l_touch_mode;
	parsed = PE_parse_boot_argn(GTA4L_HIMAX_SPIMODE_ARG, &value,
	    sizeof(value));
	if (parsed && ((value == 1) || (value == 3))) {
		gta4l_touch_mode = (uint32_t)value;
	}
	value = 1;
	parsed = PE_parse_boot_argn(GTA4L_HIMAX_HID_ARG, &value,
	    sizeof(value));
	gta4l_touch_hid = (parsed && (value == 0)) ? 0u : 1u;
	value = 1;
	parsed = PE_parse_boot_argn(GTA4L_HIMAX_POLL_ARG, &value,
	    sizeof(value));
	gta4l_touch_poll = (parsed && (value == 0)) ? 0u : 1u;
	value = 1;
	parsed = PE_parse_boot_argn(GTA4L_HIMAX_RESET_ARG, &value,
	    sizeof(value));
	gta4l_touch_reset_gpio = (parsed && (value == 0)) ? 0u : 1u;
	gta4l_himax.spi_mode = gta4l_touch_mode;
	gta4l_himax.hid_requested = gta4l_touch_hid;
}

static void
gta4l_himax_thread(void *parameter, wait_result_t result)
{
	(void)parameter;
	(void)result;
	/* The deadline is armed by load_init_program() after bsd_init()
	 * returns. Wait long enough that a hung probe can never block it. */
	IOSleep(60000u);
	gta4l_himax_run();
	/* Ensure NativeHidInput (and Power/Volume buttons) still starts even if
	 * touch probe exited early on an unsupported or missing firmware blob. */
	gta4l_hid_start();
	IOLog("GTA4L-HIMAX: exit st=%u err=%d id=%02x%02x%02x%02x "
	    "hid=%d/%d/%u mc=%08x cc=%08x/%08x tr=%u/%u "
	    "gs=%08x/%08x/%u rcg=%08x/%08x\n",
	    (unsigned int)gta4l_himax.stage, (int)gta4l_himax.error,
	    (unsigned int)gta4l_himax.id[0], (unsigned int)gta4l_himax.id[1],
	    (unsigned int)gta4l_himax.id[2], (unsigned int)gta4l_himax.id[3],
	    gta4l_hid_state[0], gta4l_hid_state[7],
	    (unsigned int)gta4l_hid_driver,
	    (unsigned int)gta4l_himax.main_crc,
	    (unsigned int)gta4l_himax.cfg_crc_sw,
	    (unsigned int)gta4l_himax.cfg_crc_hw,
	    (unsigned int)gta4l_himax.main_tries,
	    (unsigned int)gta4l_himax.cfg_tries,
	    (unsigned int)gta4l_himax.geni_irq,
	    (unsigned int)gta4l_himax.geni_status,
	    (unsigned int)gta4l_himax.geni_snap,
	    (unsigned int)gta4l_himax.rcg_cfg,
	    (unsigned int)gta4l_himax.rcg_cmd);
	thread_terminate(current_thread());
}

void
gta4l_himax_start(void)
{
	thread_t thread;
	kern_return_t started;

	if (gta4l_touch_enabled == 0u) {
		uint32_t nt = 0u;

		if (!((PE_parse_boot_argn("gta4l-touch-nt", &nt,
		    sizeof(nt)) != 0) && (nt != 0u)) &&
		    !((PE_parse_boot_argn("gta4l-touch-nt-hid", &nt,
		    sizeof(nt)) != 0) && (nt != 0u))) {
			return;
		}
	}
	started = kernel_thread_start(gta4l_himax_thread, NULL, &thread);
	if (started != KERN_SUCCESS) {
		IOLog("GTA4L-HIMAX: probe thread start failed (%d)\n",
		    (int)started);
	}
}

void
gta4l_himax_run(void)
{
	uint32_t path = 0u;
	uint32_t is_default = 0u;
	uint32_t index;
	uint32_t panel = 0u;
	uint32_t fw = 0u;
	uint32_t cid = 0u;
	char customer[13];
	char project[13];
	struct himax_blob blob;
	int result;

	{
		char nt_line[512];
		uint32_t nt_enabled = 0u;
		uint32_t nt_hid = 0u;

		/* The Novatek driver owns SE0 and never returns from its poll
		 * loop, so it runs before the Himax path. The diagnostic token
		 * keeps the one-line panic report. */
		/* The installer's container names the fitted panel with its
		 * controller prefix, so one BOOT image covers both chips. An
		 * explicit argument still wins, and the diagnostic token above
		 * keeps its one-line report. */
		if ((PE_parse_boot_argn("gta4l-touch-nt-hid", &nt_hid,
		    sizeof(nt_hid)) != 0) && (nt_hid != 0u)) {
			(void)gta4l_novatek_run();
			return;
		}
		if ((PE_parse_boot_argn("gta4l-touch-nt", &nt_enabled,
		    sizeof(nt_enabled)) == 0) || (nt_enabled == 0u)) {
			char panel[32] = { 0 };
			char injected[32] = { 0 };
			const char *token;

			(void)PE_parse_boot_argn("gta4l-touch-nt-panel",
			    injected, sizeof(injected));
			(void)gta4l_emmc_touch_firmware_panel(panel,
			    sizeof(panel));
			IOLog("GTA4L-TOUCH: arg='%s' container='%s'\n",
			    injected, panel);
			/* The bootloader's live token wins; the container is
			 * the fallback. Neither may send another controller's
			 * panel into the Himax probe. */
			token = (injected[0] != '\0') ? injected : panel;
			if (strncmp(token, "nt36523_", 8) == 0) {
				(void)gta4l_novatek_run();
				return;
			}
			if ((token[0] != '\0') &&
			    (strncmp(token, "hx83102", 7) != 0)) {
				IOLog("GTA4L-TOUCH: no driver for panel %s\n",
				    token);
				return;
			}
		}
		if ((PE_parse_boot_argn("gta4l-touch-nt", &nt_enabled,
		    sizeof(nt_enabled)) != 0) && (nt_enabled != 0u) &&
		    (gta4l_novatek_probe_line(nt_line,
		    sizeof(nt_line)) != 0)) {
			panic("%s", nt_line);
		}
	}
	if (gta4l_touch_enabled == 0u) {
		return;
	}
	gta4l_himax.stage = GTA4L_HIMAX_STAGE_BOOT;
	gta4l_himax.error = 0;
	gta4l_himax.halt_mask = 0u;
	gta4l_delay_fault = 0u;
	index = gta4l_himax_panel_select(&is_default);
	gta4l_himax.panel_default = is_default;
	if ((gta4l_panel_count == 0u) || (index >= gta4l_panel_count)) {
		gta4l_himax.error = HIMAX_ERR_PARAM;
		return;
	}
	gta4l_panel = &gta4l_panels[index];
	/* The installer's container wins over the embedded blob; it holds the
	 * blob this tablet's own vendor partition shipped. */
	if (gta4l_panel->firmware != NULL) {
		const uint8_t *blob = NULL;
		uint32_t bytes = 0u;

		if (gta4l_emmc_touch_firmware(gta4l_panel->firmware, &blob,
		    &bytes) != 0) {
			gta4l_panel_active = *gta4l_panel;
			gta4l_panel_active.blob = blob;
			gta4l_panel_active.size = bytes;
			gta4l_panel = &gta4l_panel_active;
		}
	}
	if ((gta4l_panel->blob == NULL) || (gta4l_panel->size == 0u)) {
		gta4l_himax.error = HIMAX_ERR_BLOB;
		return;
	}
	/* Stage 1: clocks before any QUP register. The stage and the progress
	 * marker are set before the first map, so a hang at the GCC page is
	 * distinguishable from a hang later. */
	gta4l_himax.stage = GTA4L_HIMAX_STAGE_CLOCK;
	gta4l_himax.error = GTA4L_HIMAX_PROGRESS_MAP;
	gta4l_gcc_vote = ml_io_map(GTA4L_GCC_VOTE_PHYS, 0x1000u);
	gta4l_gcc_branch = ml_io_map(GTA4L_GCC_BRANCH_PHYS,
	    GTA4L_GCC_BRANCH_SIZE);
	gta4l_tlmm = ml_io_map(GTA4L_TLMM_WEST_PHYS, GTA4L_TLMM_WEST_SIZE);
	gta4l_tlmm_east = ml_io_map(GTA4L_TLMM_EAST_PHYS,
	    GTA4L_TLMM_EAST_SIZE);
	if ((gta4l_gcc_vote == 0u) || (gta4l_gcc_branch == 0u) ||
	    (gta4l_tlmm == 0u) || (gta4l_tlmm_east == 0u)) {
		gta4l_himax.error = HIMAX_ERR_IO;
		return;
	}
	if (gta4l_himax_vote_clocks() != 0) {
		gta4l_himax.error = HIMAX_ERR_TIMEOUT;
		return;
	}
	/* The clock gate passed; only now is the QUP block mapped. -105 covers
	 * the maps, the SE snapshot and the GENI setup. */
	gta4l_himax.error = GTA4L_HIMAX_PROGRESS_QUP;
	gta4l_qup_wrap = ml_io_map(GTA4L_QUP_WRAP_PHYS, GTA4L_QUP_WRAP_SIZE);
	gta4l_se0 = ml_io_map(GTA4L_QUP_SE0_PHYS, GTA4L_QUP_SE0_SIZE);
	if ((gta4l_qup_wrap == 0u) || (gta4l_se0 == 0u)) {
		gta4l_himax.error = HIMAX_ERR_IO;
		return;
	}
	gta4l_himax.stage = GTA4L_HIMAX_STAGE_PINS;
	gta4l_himax_snapshot_pins();
	gta4l_himax_pins_init();
	gta4l_himax.stage = GTA4L_HIMAX_STAGE_SPI;
	gta4l_himax.se_proto =
	    (gta4l_himax_read32(gta4l_se0, GENI_FW_REVISION_RO) >> 8) & 0xFFu;
	gta4l_himax.se_fw_revision =
	    gta4l_himax_read32(gta4l_se0, GENI_FW_REVISION_RO) & 0xFFu;
	result = gta4l_himax_spi_init();
	if (result != 0) {
		gta4l_himax.error = result;
		return;
	}
	gta4l_himax_loopback();
	/* Install the transport before the first Himax register access. T1c
	 * skipped this, so the zeroed bus returned HIMAX_ERR_PARAM (-1) at
	 * stage 4 without sending a single SPI byte. */
	himax_bus_init(&gta4l_bus, &gta4l_io);
	gta4l_himax.stage = GTA4L_HIMAX_STAGE_ID;
	result = gta4l_himax_identify(&path);
	gta4l_himax.reset_path = path;
	if (result != HIMAX_OK) {
		gta4l_himax.error = result;
		return;
	}
	gta4l_himax.stage = (path == 0u) ? GTA4L_HIMAX_STAGE_ID :
	    ((path == 1u) ? GTA4L_HIMAX_STAGE_ID_SOFT :
	    GTA4L_HIMAX_STAGE_ID_GPIO);

	/* Stage 7: descriptor and partition table before any SRAM write. */
	gta4l_himax.stage = GTA4L_HIMAX_STAGE_BLOB;
	result = himax_blob_parse(gta4l_panel->blob, gta4l_panel->size,
	    &blob);
	if (result != HIMAX_OK) {
		gta4l_himax.error = result;
		return;
	}
	gta4l_himax.blob_parts = blob.parts;
	gta4l_himax.main_crc = himax_crc32c(
	    blob.data + blob.part[0].offset, blob.part[0].len);
	if (gta4l_himax.main_crc != 0u) {
		gta4l_himax.error = HIMAX_ERR_BLOB;
		return;
	}
	/* Verified panels pin their identity; the others only require a valid
	 * image, because their metadata has not been read on hardware yet. */
	if (((gta4l_panel->fw_version != 0u) &&
	    (blob.fw_version != gta4l_panel->fw_version)) ||
	    ((gta4l_panel->cid_version != 0u) &&
	    (blob.cid_version != gta4l_panel->cid_version)) ||
	    ((gta4l_panel->panel_version != 0u) &&
	    (blob.panel_version != gta4l_panel->panel_version)) ||
	    ((gta4l_panel->customer != NULL) &&
	    (strcmp((const char *)blob.customer, gta4l_panel->customer) != 0))) {
		gta4l_himax.error = HIMAX_ERR_BLOB;
		return;
	}

	/* Stage 8: upload and CRCs. */
	gta4l_himax.stage = GTA4L_HIMAX_STAGE_UPLOAD;
	result = himax_upload(&gta4l_bus, &blob, gta4l_cfg,
	    sizeof(gta4l_cfg), (path == 2u) ? 1 : 0, &gta4l_upload);
	gta4l_himax.main_crc = gta4l_upload.main_crc;
	gta4l_himax.cfg_crc_sw = gta4l_upload.cfg_crc_sw;
	gta4l_himax.cfg_crc_hw = gta4l_upload.cfg_crc_hw;
	gta4l_himax.main_tries = gta4l_upload.main_tries;
	gta4l_himax.cfg_tries = gta4l_upload.cfg_tries;
	if (result != HIMAX_OK) {
		gta4l_himax.error = result;
		return;
	}

	/* Stage 9: firmware metadata readback. */
	gta4l_himax.stage = GTA4L_HIMAX_STAGE_VERSION;
	result = gta4l_himax_read_info(&panel, &fw, &cid, customer, project);
	if (result != HIMAX_OK) {
		gta4l_himax.error = result;
		return;
	}
	gta4l_himax.fw_version = fw;
	gta4l_himax.cid_version = cid;
	gta4l_himax.panel_version = panel;
	if ((fw != blob.fw_version) || (cid != blob.cid_version) ||
	    (panel != blob.panel_version) ||
	    (strcmp(customer, (const char *)blob.customer) != 0)) {
		IOLog("GTA4L-HIMAX: version mismatch read=%04x/%04x/%02x/%s "
		    "blob=%04x/%04x/%02x/%s\n", fw, cid, panel, customer,
		    (unsigned)blob.fw_version, (unsigned)blob.cid_version,
		    (unsigned)blob.panel_version, (const char *)blob.customer);
		gta4l_himax.error = HIMAX_ERR_STATE;
		return;
	}

	/* The readback left the controller in safe mode; start the firmware
	 * before the event path. */
	result = himax_sense_on(&gta4l_bus);
	if (result != HIMAX_OK) {
		gta4l_himax.error = result;
		return;
	}

	/* Stage 10: the event path. */
	gta4l_himax.stage = GTA4L_HIMAX_STAGE_EVENTS;
	result = gta4l_himax_start_events();
	if (result != 0) {
		gta4l_himax.error = result;
		return;
	}
	if (gta4l_touch_hid != 0u) {
		gta4l_hid_start();
	}
	gta4l_himax.stage = GTA4L_HIMAX_STAGE_DONE;
	IOLog("GTA4L-HIMAX: ready reset=%u irq=%u poll=%u\n", path,
	    gta4l_himax.irq_attached, gta4l_touch_poll);
}

int
gta4l_himax_report(char *out, size_t size)
{
	int written;

	if ((out == NULL) || (size == 0u)) {
		return 0;
	}
	if (gta4l_himax.stage >= GTA4L_HIMAX_STAGE_BLOB) {
		/* Centre-area line so the touch result fits the panic screen.
		 * The identify-only fields return automatically when a boot
		 * fails before stage 7. */
		written = snprintf(out, size,
		    "\ngta4l t1: st=%u/%d id=%02x%02x%02x%02x "
		    "fw=%04x/%04x/%02x cc=%08x/%08x "
		    "poll=%u ev=%u dn=%u up=%u max=%u last=%u/%u/%u "
		    "ck=%u raw=%u hid=%u/%u eg=%u lo=%u rd=%u re=%u de=%u "
		    "z=%u x=%u hd=%04x fb=%u hs=%d/%d/%u/%u/%x",
		    (unsigned int)gta4l_himax.stage,
		    (int)gta4l_himax.error,
		    (unsigned int)gta4l_himax.id[0],
		    (unsigned int)gta4l_himax.id[1],
		    (unsigned int)gta4l_himax.id[2],
		    (unsigned int)gta4l_himax.id[3],
		    (unsigned int)gta4l_himax.fw_version,
		    (unsigned int)gta4l_himax.cid_version,
		    (unsigned int)gta4l_himax.panel_version,
		    (unsigned int)gta4l_himax.cfg_crc_sw,
		    (unsigned int)gta4l_himax.cfg_crc_hw,
		    (unsigned int)gta4l_himax.poll_count,
		    (unsigned int)gta4l_himax.event_count,
		    (unsigned int)gta4l_himax.down_count,
		    (unsigned int)gta4l_himax.up_count,
		    (unsigned int)gta4l_himax.max_id,
		    (unsigned int)gta4l_himax.last_count,
		    (unsigned int)gta4l_himax.last_x,
		    (unsigned int)gta4l_himax.last_y,
		    (unsigned int)gta4l_himax.checksum_fail,
		    (unsigned int)gta4l_himax.raw_events,
		    (unsigned int)gta4l_himax.hid_requested,
		    (unsigned int)gta4l_himax.hid_reports,
		    (unsigned int)gta4l_himax.edge_count,
		    (unsigned int)gta4l_himax.low_samples,
		    (unsigned int)gta4l_himax.read_count,
		    (unsigned int)gta4l_himax.read_errors,
		    (unsigned int)gta4l_himax.decode_errors,
		    (unsigned int)gta4l_himax.zero_reports,
		    (unsigned int)gta4l_himax.exception_count,
		    (unsigned int)gta4l_himax.last_hdr,
		    (unsigned int)gta4l_himax.fallback_reports,
		    gta4l_hid_state[0],
		    gta4l_hid_state[7],
		    (unsigned int)gta4l_hid_driver,
		    (unsigned int)native_hid_input_events[6],
		    (unsigned int)native_hid_input_results[6]);
	} else {
		written = snprintf(out, size,
		    "\ngta4l t1: st=%u/%d id=%02x%02x%02x%02x r=%u/%u m=%u/%u "
		    "se=%u/%u rcg=%08x/%08x h=%x blob=%u mc=%08x cc=%08x/%08x "
		    "tr=%u/%u fw=%04x/%04x/%02x irq=%u/%u poll=%u ev=%u dn=%u "
		    "up=%u ck=%u raw=%u last=%u/%u/%u max=%u hid=%u/%u "
		    "ci=%02x/%02x sm=%08x/%08x/%u gs=%08x/%08x/%u "
		    "pin=%08x/%08x/%08x/%08x/%08x/%08x "
		    "%08x/%08x/%08x/%08x/%08x/%08x lb=%u/%08x "
		    "p0=%02x/%02x/%08x/%08x/%u p2=%02x/%02x/%08x/%08x/%u",
		    (unsigned int)gta4l_himax.stage,
		    (int)gta4l_himax.error,
		    (unsigned int)gta4l_himax.id[0],
		    (unsigned int)gta4l_himax.id[1],
		    (unsigned int)gta4l_himax.id[2],
		    (unsigned int)gta4l_himax.id[3],
		    (unsigned int)gta4l_himax.reset_path,
		    (unsigned int)gta4l_himax.panel_default,
		    (unsigned int)gta4l_himax.spi_mode,
		    (unsigned int)gta4l_himax.clock_hz,
		    (unsigned int)gta4l_himax.se_proto,
		    (unsigned int)gta4l_himax.se_fw_revision,
		    (unsigned int)gta4l_himax.rcg_cfg,
		    (unsigned int)gta4l_himax.rcg_cmd,
		    (unsigned int)gta4l_himax.halt_mask,
		    (unsigned int)gta4l_himax.blob_parts,
		    (unsigned int)gta4l_himax.main_crc,
		    (unsigned int)gta4l_himax.cfg_crc_sw,
		    (unsigned int)gta4l_himax.cfg_crc_hw,
		    (unsigned int)gta4l_himax.main_tries,
		    (unsigned int)gta4l_himax.cfg_tries,
		    (unsigned int)gta4l_himax.fw_version,
		    (unsigned int)gta4l_himax.cid_version,
		    (unsigned int)gta4l_himax.panel_version,
		    (unsigned int)gta4l_himax.irq_attached,
		    (unsigned int)gta4l_himax.irq_count,
		    (unsigned int)gta4l_himax.poll_count,
		    (unsigned int)gta4l_himax.event_count,
		    (unsigned int)gta4l_himax.down_count,
		    (unsigned int)gta4l_himax.up_count,
		    (unsigned int)gta4l_himax.checksum_fail,
		    (unsigned int)gta4l_himax.raw_events,
		    (unsigned int)gta4l_himax.last_count,
		    (unsigned int)gta4l_himax.last_x,
		    (unsigned int)gta4l_himax.last_y,
		    (unsigned int)gta4l_himax.max_id,
		    (unsigned int)gta4l_himax.hid_requested,
		    (unsigned int)gta4l_himax.hid_reports,
		    (unsigned int)gta4l_bus.conti_readback,
		    (unsigned int)gta4l_bus.incr4_readback,
		    (unsigned int)gta4l_bus.safe_mode_first,
		    (unsigned int)gta4l_bus.safe_mode_last,
		    (unsigned int)gta4l_bus.safe_mode_tries,
		    (unsigned int)gta4l_himax.geni_irq,
		    (unsigned int)gta4l_himax.geni_status,
		    (unsigned int)gta4l_himax.geni_snap,
		    (unsigned int)gta4l_himax.pin_ctl[0],
		    (unsigned int)gta4l_himax.pin_ctl[1],
		    (unsigned int)gta4l_himax.pin_ctl[2],
		    (unsigned int)gta4l_himax.pin_ctl[3],
		    (unsigned int)gta4l_himax.pin_ctl[4],
		    (unsigned int)gta4l_himax.pin_ctl[5],
		    (unsigned int)gta4l_himax.pin_io[0],
		    (unsigned int)gta4l_himax.pin_io[1],
		    (unsigned int)gta4l_himax.pin_io[2],
		    (unsigned int)gta4l_himax.pin_io[3],
		    (unsigned int)gta4l_himax.pin_io[4],
		    (unsigned int)gta4l_himax.pin_io[5],
		    (unsigned int)gta4l_himax.loopback_ok,
		    (unsigned int)gta4l_himax.loopback_rx,
		    (unsigned int)gta4l_himax.attempt[0].conti,
		    (unsigned int)gta4l_himax.attempt[0].incr4,
		    (unsigned int)gta4l_himax.attempt[0].first,
		    (unsigned int)gta4l_himax.attempt[0].last,
		    (unsigned int)gta4l_himax.attempt[0].tries,
		    (unsigned int)gta4l_himax.attempt[2].conti,
		    (unsigned int)gta4l_himax.attempt[2].incr4,
		    (unsigned int)gta4l_himax.attempt[2].first,
		    (unsigned int)gta4l_himax.attempt[2].last,
		    (unsigned int)gta4l_himax.attempt[2].tries);
	}
	if (written < 0) {
		return 0;
	}
	if ((size_t)written >= size) {
		return (int)size - 1;
	}
	return written;
}
