// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * gta4l Rung U1 USB bring-up (18-only, default-on; gta4l-usb=<mask> overrides
 * the stage mask and 0 disables it).
 *
 * Stage bits: 1 read-only handoff audit, 2 GCC/BCR/QUSB2 PHY init,
 * 4 QSCRATCH UTMI select + DWC3 HS device start. The stages run in a
 * kernel thread after 8 s so the persistent log ring is active and every
 * line is flushed before the next risky access. No PMIC write is made;
 * PMI632 is read through the SPMI observer only (gating the PHY reset on
 * APSD completion and the VBUS override on USBIN plug + APSD done).
 * Ported from LineageOS phy-msm-qusb.c, dwc3-qcom.c, dwc3 core/gadget,
 * gcc-bengal.c and the live.dts board pairs recorded in
 * docs/usb-and-recovery-reboot-plan.md section 3.
 */
#include <sys/types.h>
#include <pexpert/pexpert.h>
#include <machine/machine_routines.h>
#include <kern/thread.h>
#include <kern/debug.h>

#include "Gta4lUsbCore.h"

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern void IODelay(unsigned int microseconds);
extern void IOSleep(unsigned int milliseconds);
extern void thread_terminate(thread_t thread);
extern void gta4l_log_flush_now(void);
extern void FlushPoC_DcacheRegion(vm_offset_t, size_t);
extern int gta4l_reset_recovery(void);
extern void *IOMallocContiguous(vm_size_t size, vm_size_t alignment,
    uint64_t *physicalAddress);

#define USB_LOG(fmt, ...) do { \
	kprintf("GTA4L-USB " fmt "\n", ##__VA_ARGS__); \
	gta4l_log_flush_now(); \
} while (0)

/* GCC (gcc-bengal.c). */
#define USB_GCC_BASE 0x01400000u
#define USB_GCC_SIZE 0x000a0000u
#define USB_GCC_GDSC 0x0001a004u
#define USB_GCC_BCR_USB30 0x0001a000u
#define USB_GCC_BCR_QUSB2 0x0001c000u
#define USB_GCC_BCR_AHB2PHY 0x0001d000u
#define USB_GCC_MASTER_CFG 0x0001a010u
#define USB_GCC_SLEEP_CFG 0x0001a014u
#define USB_GCC_MOCK_UTMI_CFG 0x0001a018u
#define USB_GCC_MASTER_RCG 0x0001a01cu
#define USB_GCC_MOCK_UTMI_RCG 0x0001a034u
#define USB_GCC_MOCK_UTMI_DIV 0x0001a04cu
#define USB_GCC_PHY_AUX_RCG 0x0001a060u
#define USB_GCC_PHY_C0M_AUX_CFG 0x0001a054u
#define USB_GCC_PHY_PIPE_CFG 0x0001a058u
#define USB_GCC_SYS_NOC_CFG 0x0001a080u
#define USB_GCC_CFG_NOC_CFG 0x0001a084u
#define USB_GCC_AHB2PHY_USB_CFG 0x0001d008u
#define USB_GCC_CLKREF_CFG 0x0009f000u

/* QUSB2 PHY (phy-msm-qusb.c). */
#define USB_QUSB2_BASE 0x01613000u
#define USB_QUSB2_SIZE 0x00001000u
#define USB_EUD_BASE 0x01612000u
#define USB_QUSB2_PLL_TEST 0x04u
#define USB_QUSB2_PLL_TUNE 0x08u
#define USB_QUSB2_PLL_USER_CTL1 0x0cu
#define USB_QUSB2_PLL_USER_CTL2 0x10u
#define USB_QUSB2_PLL_PWR_CTRL 0x18u
#define USB_QUSB2_PLL_AUTOPGM_CTL1 0x1cu
#define USB_QUSB2_PLL_STATUS 0x38u
#define USB_QUSB2_PORT_TUNE1 0x80u
#define USB_QUSB2_PORT_TUNE2 0x84u
#define USB_QUSB2_PORT_TUNE3 0x88u
#define USB_QUSB2_PORT_TUNE4 0x8cu
#define USB_QUSB2_PORT_TUNE5 0x90u
#define USB_QUSB2_PORT_TEST2 0x9cu
#define USB_QUSB2_PORT_POWERDOWN 0xb4u
#define USB_QUSB2_PORT_INTR_CTRL 0xbcu
#define USB_QUSB2_PLL_LOCK (1u << 5)
#define USB_QUSB2_POWERDOWN (1u << 0)
#define USB_QUSB2_FREEZIO_N (1u << 1)
#define USB_QUSB2_CLAMP_N_EN (1u << 5)
#define USB_QUSB2_DISABLE (USB_QUSB2_CLAMP_N_EN | USB_QUSB2_FREEZIO_N | \
	USB_QUSB2_POWERDOWN)
#define USB_QUSB2_ENABLE (USB_QUSB2_CLAMP_N_EN | USB_QUSB2_FREEZIO_N)
#define USB_QUSB2_PLL_TEST_SE (1u << 7)
#define USB_TCSR_CLAMP_BASE 0x003cb000u
#define USB_TCSR_CLAMP_SIZE 0x00001000u
#define USB_TCSR_CLAMP_OFF 0x250u
#define USB_EFUSE_BASE 0x01b40000u
#define USB_EFUSE_SIZE 0x00001000u
#define USB_EFUSE_TUNE2_OFF 0x258u

/* DWC3 core and QSCRATCH (dwc3-core.h, dwc3-qcom.c). */
#define USB_DWC3_BASE 0x04e00000u
#define USB_DWC3_SIZE 0x00010000u
#define USB_DWC3_GCTL 0xc110u
#define USB_DWC3_GSNPSID 0xc120u
#define USB_DWC3_GUSB2PHYCFG 0xc200u
#define USB_DWC3_GUSB3PIPECTL 0xc2c0u
#define USB_DWC3_GEVNTADRLO 0xc400u
#define USB_DWC3_GEVNTADRHI 0xc404u
#define USB_DWC3_GEVNTSIZ 0xc408u
#define USB_DWC3_GEVNTCOUNT 0xc40cu
#define USB_DWC3_GHWPARAMS0 0xc140u
#define USB_DWC3_GHWPARAMS1 0xc144u
#define USB_DWC3_GHWPARAMS2 0xc148u
#define USB_DWC3_GHWPARAMS3 0xc14cu
#define USB_DWC3_GHWPARAMS4 0xc150u
#define USB_DWC3_GHWPARAMS6 0xc158u
#define USB_DWC3_DCFG 0xc700u
#define USB_DWC3_DCTL 0xc704u
#define USB_DWC3_DEVTEN 0xc708u
#define USB_DWC3_DSTS 0xc70cu
#define USB_DWC3_GCTL_PRTCAP_DEVICE (2u << 12)
#define USB_DWC3_GCTL_PRTCAP_MASK (3u << 12)
#define USB_DWC3_GUSB2PHYCFG_SUSPHY (1u << 6)
#define USB_DWC3_GUSB2PHYCFG_ENBLSLPM (1u << 8)
#define USB_DWC3_GUSB2PHYCFG_ULPI_UTMI (1u << 4)
#define USB_DWC3_GUSB2PHYCFG_PHYIF_MASK (1u << 3)
#define USB_DWC3_GUSB2PHYCFG_USBTRDTIM_MASK (0xfu << 10)
#define USB_DWC3_GUSB2PHYCFG_UTMI8_TRDTIM (9u << 10)
#define USB_DWC3_DCFG_SPEED_MASK 0x7u
#define USB_DWC3_DCFG_DEVADDR_MASK (0x7fu << 3)
#define USB_DWC3_DCTL_RUN_STOP (1u << 31)
#define USB_DWC3_DCTL_CSFTRST (1u << 30)
#define USB_DWC3_DCTL_KEEP_CONNECT (1u << 19)
#define USB_DWC3_DSTS_DEVCTRLHLT (1u << 22)
#define USB_DWC3_EVENT_SIZE 4096u
#define USB_QSCRATCH_BASE 0x04ef8800u
#define USB_QSCRATCH_SIZE 0x00000400u
#define USB_QSCRATCH_GENERAL_CFG 0x08u
#define USB_SCRATCH_HS_PHY_CTRL 0x10u
#define USB_SCRATCH_SS_PHY_CTRL 0x30u
#define USB_SCRATCH_PIPE_UTMI_CLK_SEL (1u << 0)
#define USB_SCRATCH_PIPE3_PHYSTATUS_SW (1u << 3)
#define USB_SCRATCH_PIPE_UTMI_CLK_DIS (1u << 8)
#define USB_SCRATCH_UTMI_OTG_VBUS_VALID (1u << 20)
#define USB_SCRATCH_SW_SESSVLD_SEL (1u << 28)
#define USB_SCRATCH_LANE0_PWR_PRESENT (1u << 24)

/* SPMI observer (PMI632 USID 2, read-only). */
#define USB_SPMI_CORE_BASE 0x01c40000u
#define USB_SPMI_CORE_SIZE 0x00003000u
#define USB_SPMI_CNFG_BASE 0x01c0a000u
#define USB_SPMI_CNFG_SIZE 0x00001000u
#define USB_SPMI_OBS_BASE 0x03e00000u
#define USB_SPMI_OBS_SIZE 0x00100000u
#define USB_SPMI_VERSION 0x0000u
#define USB_SPMI_FEATURES 0x0004u
#define USB_SPMI_MAP_V5 0x0900u
#define USB_SPMI_MAP_V7 0x2000u
#define USB_SPMI_APID_MAX 512u
#define USB_SPMI_OBS_CMD 0x00u
#define USB_SPMI_OBS_STATUS 0x08u
#define USB_SPMI_OBS_RDATA0 0x18u
#define USB_SPMI_STATUS_DONE (1u << 0)
#define USB_SPMI_STATUS_ERRORS 0x0eu
#define USB_SPMI_CMD_READ 15u
#define USB_SPMI_POLL_LIMIT 10000u
#define USB_PMI632_USBIN_PPID 0x213u
#define USB_PMI632_USBIN_RT_STS 0x10u
#define USB_PMI632_USBIN_STATUS 0x06u
#define USB_PMI632_APSD_STATUS 0x07u
#define USB_PMI632_APSD_RESULT 0x08u
#define USB_PMI632_APSD_DONE (1u << 0)
#define USB_PMI632_USBIN_PLUGIN (1u << 4)
#define USB_PMI632_TYPEC_PPID 0x215u
#define USB_PMI632_TYPEC_STATUS 0x06u

/* apps_smmu stream audit (read-only). */
#define USB_SMMU_BASE 0x0c600000u
#define USB_SMMU_SIZE 0x00080000u
#define USB_SMMU_SCR0 0x0000u
#define USB_SMMU_ID0 0x0020u
#define USB_SMMU_ID1 0x0024u
#define USB_SMMU_ID2 0x0028u
#define USB_SMMU_GFSR 0x0048u
#define USB_SMMU_GFSYNR0 0x0050u
#define USB_SMMU_SMR(n) (0x0800u + 4u * (n))
#define USB_SMMU_S2CR(n) (0x0c00u + 4u * (n))
#define USB_SMMU_MAX_STREAMS 128u
#define USB_SMMU_STREAM_SID 0x120u
#define USB_SMMU_ID1_PAGESIZE (1u << 31)
#define USB_SMMU_ID1_NUMPAGENDXB_MASK 0x7u
#define USB_SMMU_ID1_NUMCB_MASK 0xffu
#define USB_SMMU_CB_SCTLR 0x0000u
#define USB_SMMU_CB_TTBR0 0x0020u
#define USB_SMMU_CB_TCR 0x0030u
#define USB_SMMU_CB_MAIR0 0x0038u
#define USB_SMMU_CB_FSR 0x0058u
#define USB_SMMU_CB_FAR 0x0060u
#define USB_SMMU_CB_FSYNR0 0x0068u

struct usb_qusb2_pair {
	uint32_t offset;
	uint32_t value;
};

/* qcom,qusb-phy-init-seq from live.dts (value, offset pairs). */
static const struct usb_qusb2_pair usb_qusb2_init_seq[] = {
	{ USB_QUSB2_PORT_TUNE1, 0xf8u },
	{ USB_QUSB2_PORT_TUNE2, 0x30u },
	{ USB_QUSB2_PORT_TUNE3, 0x81u },
	{ USB_QUSB2_PORT_TUNE4, 0xc7u },
	{ USB_QUSB2_PLL_TUNE, 0x30u },
	{ USB_QUSB2_PLL_USER_CTL1, 0x79u },
	{ USB_QUSB2_PLL_USER_CTL2, 0x21u },
	{ USB_QUSB2_PORT_TEST2, 0x14u },
	{ USB_QUSB2_PLL_TEST, 0x80u },
	{ USB_QUSB2_PLL_AUTOPGM_CTL1, 0x9fu },
	{ USB_QUSB2_PLL_PWR_CTRL, 0x00u },
};

struct usb_spmi {
	uintptr_t core;
	uintptr_t cnfg;
	uintptr_t obs;
	uint32_t map_offset;
	uint32_t stride;
	uint32_t count;
	uint16_t map[4096];
	int ready;
};

struct usb_ctx {
	uintptr_t gcc;
	uintptr_t qusb2;
	uintptr_t eud;
	uintptr_t tcsr;
	uintptr_t efuse;
	uintptr_t dwc3;
	uintptr_t qs;
	uintptr_t smmu;
	struct usb_spmi spmi;
	void *evbuf;
	uint64_t evphys;
	void *ctrlbuf;
	uint64_t ctrlphys;
	void *trbbuf;
	uint64_t trbphys;
	void *databuf;
	uint64_t dataphys;
	struct gta4l_usb_gadget gadget;
	int gadget_ready;
};

static struct usb_ctx usb;
static volatile int usb_started;
static void usb_thread(void *, wait_result_t);

void gta4l_usb_start(void);

static inline uint32_t
usb_read32(uintptr_t base, uint32_t offset)
{
	return *(volatile uint32_t *)(base + offset);
}

static inline void
usb_write32(uintptr_t base, uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)(base + offset) = value;
}

static uint32_t
usb_rmw(uintptr_t base, uint32_t offset, uint32_t clear_mask,
    uint32_t set_mask)
{
	uint32_t value = usb_read32(base, offset);

	value &= ~clear_mask;
	value |= set_mask;
	usb_write32(base, offset, value);
	return value;
}

static uint32_t
usb_bus_read32(void *ctx, uint32_t offset)
{
	(void)ctx;
	return usb_read32(usb.dwc3, offset);
}

static void
usb_bus_write32(void *ctx, uint32_t offset, uint32_t value)
{
	(void)ctx;
	usb_write32(usb.dwc3, offset, value);
}

static void
usb_bus_flush(void *ctx, void *addr, uint32_t length)
{
	(void)ctx;
	FlushPoC_DcacheRegion((vm_offset_t)(uintptr_t)addr, length);
}

static void
usb_bus_delay(void *ctx)
{
	(void)ctx;
	IODelay(1);
}

static void
usb_bus_log(void *ctx, const char *msg, uint32_t a, uint32_t b)
{
	(void)ctx;
	USB_LOG("enum %s a=%08x b=%08x", msg, a, b);
}

static const struct gta4l_usb_bus usb_bus = {
	.read32 = usb_bus_read32,
	.write32 = usb_bus_write32,
	.flush = usb_bus_flush,
	.delay = usb_bus_delay,
	.log = usb_bus_log,
	.ctx = 0,
};

static uintptr_t
usb_map(uintptr_t *slot, uint32_t phys, uint32_t size, const char *name)
{
	if (*slot == 0u) {
		*slot = (uintptr_t)ml_io_map(phys, size);
		if (*slot == 0u) {
			USB_LOG("map %s fail", name);
		}
	}
	return *slot;
}

static int
usb_spmi_open(struct usb_spmi *s)
{
	uintptr_t core;
	uintptr_t cnfg;
	uintptr_t obs;
	uint32_t version;
	uint32_t apid;
	uint32_t i;

	if (s->ready) {
		return 1;
	}
	core = ml_io_map(USB_SPMI_CORE_BASE, USB_SPMI_CORE_SIZE);
	cnfg = ml_io_map(USB_SPMI_CNFG_BASE, USB_SPMI_CNFG_SIZE);
	obs = ml_io_map(USB_SPMI_OBS_BASE, USB_SPMI_OBS_SIZE);
	if (core == 0u || cnfg == 0u || obs == 0u) {
		return 0;
	}
	s->core = core;
	s->cnfg = cnfg;
	s->obs = obs;
	version = usb_read32(core, USB_SPMI_VERSION);
	if (version >= 0x50000000u && version < 0x70000000u) {
		s->map_offset = USB_SPMI_MAP_V5;
		s->stride = 0x80u;
	} else if (version >= 0x70000000u && version < 0x80000000u) {
		s->map_offset = USB_SPMI_MAP_V7;
		s->stride = 0x20u;
	} else {
		return 0;
	}
	s->count = usb_read32(core, USB_SPMI_FEATURES) & 0x7ffu;
	if (s->count > USB_SPMI_APID_MAX) {
		s->count = USB_SPMI_APID_MAX;
	}
	for (i = 0; i < 4096u; i++) {
		s->map[i] = 0xffffu;
	}
	for (apid = 0; apid < s->count; apid++) {
		uint32_t value = usb_read32(core,
		    s->map_offset + 4u * apid);
		uint32_t ppid;

		if (value == 0u) {
			continue;
		}
		ppid = (value >> 8) & 0xfffu;
		if (s->map[ppid] == 0xffffu) {
			s->map[ppid] = (uint16_t)apid;
		}
	}
	s->ready = 1;
	return 1;
}

/* Read-only SPMI observer transaction; the command word is the only store. */
static int
usb_spmi_read8(struct usb_spmi *s, uint32_t ppid, uint32_t offset)
{
	uint16_t apid;
	uintptr_t channel;
	uint32_t command;
	uint32_t status = 0;
	uint32_t i;

	if (!s->ready) {
		return -1;
	}
	apid = s->map[ppid & 0xfffu];
	if (apid == 0xffffu) {
		return -1;
	}
	channel = s->obs + s->stride * (uint32_t)apid;
	command = (USB_SPMI_CMD_READ << 27) | ((offset & 0xffu) << 4);
	usb_write32(channel, USB_SPMI_OBS_CMD, command);
	__asm__ volatile("dsb sy" ::: "memory");
	for (i = 0; i < USB_SPMI_POLL_LIMIT; i++) {
		status = usb_read32(channel, USB_SPMI_OBS_STATUS);
		if (status & USB_SPMI_STATUS_DONE) {
			break;
		}
		IODelay(1);
	}
	if ((status & USB_SPMI_STATUS_DONE) == 0u) {
		return -2;
	}
	if (status & USB_SPMI_STATUS_ERRORS) {
		return -3;
	}
	__asm__ volatile("dmb sy" ::: "memory");
	return (int)(usb_read32(channel, USB_SPMI_OBS_RDATA0) & 0xffu);
}

static int
usb_pmi_read(int *plug, int *usbin, int *apsd, int *apsd_res, int *typec)
{
	struct usb_spmi *s = &usb.spmi;

	if (!usb_spmi_open(s)) {
		*plug = -1;
		*usbin = -1;
		*apsd = -1;
		*apsd_res = -1;
		*typec = -1;
		return 0;
	}
	*plug = usb_spmi_read8(s, USB_PMI632_USBIN_PPID,
	    USB_PMI632_USBIN_RT_STS);
	*usbin = usb_spmi_read8(s, USB_PMI632_USBIN_PPID,
	    USB_PMI632_USBIN_STATUS);
	*apsd = usb_spmi_read8(s, USB_PMI632_USBIN_PPID,
	    USB_PMI632_APSD_STATUS);
	*apsd_res = usb_spmi_read8(s, USB_PMI632_USBIN_PPID,
	    USB_PMI632_APSD_RESULT);
	*typec = usb_spmi_read8(s, USB_PMI632_TYPEC_PPID,
	    USB_PMI632_TYPEC_STATUS);
	return *plug >= 0 && *apsd >= 0;
}

static void
usb_audit_gcc(void)
{
	static const uint32_t clks[] = {
		USB_GCC_MASTER_CFG, USB_GCC_SLEEP_CFG, USB_GCC_MOCK_UTMI_CFG,
		USB_GCC_PHY_C0M_AUX_CFG, USB_GCC_PHY_PIPE_CFG,
		USB_GCC_SYS_NOC_CFG, USB_GCC_CFG_NOC_CFG,
		USB_GCC_AHB2PHY_USB_CFG, USB_GCC_CLKREF_CFG,
	};
	uint32_t i;
	uint32_t v;

	v = usb_read32(usb.gcc, USB_GCC_GDSC);
	USB_LOG("audit gdsc=%08x on=%d", v, gta4l_usb_gdsc_on(v));
	for (i = 0; i < sizeof(clks) / sizeof(clks[0]); i++) {
		v = usb_read32(usb.gcc, clks[i]);
		USB_LOG("audit clk off=%05x cbcr=%08x en=%d", clks[i], v,
		    gta4l_usb_clk_enabled(v));
	}
	USB_LOG("audit gcc rcg master=%08x mutmi=%08x div=%08x aux=%08x",
	    usb_read32(usb.gcc, USB_GCC_MASTER_RCG),
	    usb_read32(usb.gcc, USB_GCC_MOCK_UTMI_RCG),
	    usb_read32(usb.gcc, USB_GCC_MOCK_UTMI_DIV),
	    usb_read32(usb.gcc, USB_GCC_PHY_AUX_RCG));
	USB_LOG("audit gcc bcr usb30=%08x qusb2=%08x ahb2phy=%08x",
	    usb_read32(usb.gcc, USB_GCC_BCR_USB30),
	    usb_read32(usb.gcc, USB_GCC_BCR_QUSB2),
	    usb_read32(usb.gcc, USB_GCC_BCR_AHB2PHY));
}

static void
usb_audit_dwc3(void)
{
	uint32_t gdsc = usb_read32(usb.gcc, USB_GCC_GDSC);
	uint32_t master = usb_read32(usb.gcc, USB_GCC_MASTER_CFG);
	uint32_t id;
	uint32_t dsts;
	uint32_t ghw1;

	if (!gta4l_usb_gdsc_on(gdsc) || !gta4l_usb_clk_enabled(master)) {
		USB_LOG("audit dwc3 skip gdsc=%d master=%d",
		    gta4l_usb_gdsc_on(gdsc),
		    gta4l_usb_clk_enabled(master));
		return;
	}
	id = usb_read32(usb.dwc3, USB_DWC3_GSNPSID);
	ghw1 = usb_read32(usb.dwc3, USB_DWC3_GHWPARAMS1);
	USB_LOG("audit dwc3 id=%08x gctl=%08x ghw0=%08x ghw1=%08x "
	    "ghw2=%08x ghw3=%08x",
	    id, usb_read32(usb.dwc3, USB_DWC3_GCTL),
	    usb_read32(usb.dwc3, USB_DWC3_GHWPARAMS0), ghw1,
	    usb_read32(usb.dwc3, USB_DWC3_GHWPARAMS2),
	    usb_read32(usb.dwc3, USB_DWC3_GHWPARAMS3));
	USB_LOG("audit dwc3 ghw4=%08x ghw6=%08x g2cfg=%08x g3pipectl=%08x",
	    usb_read32(usb.dwc3, USB_DWC3_GHWPARAMS4),
	    usb_read32(usb.dwc3, USB_DWC3_GHWPARAMS6),
	    usb_read32(usb.dwc3, USB_DWC3_GUSB2PHYCFG),
	    usb_read32(usb.dwc3, USB_DWC3_GUSB3PIPECTL));
	USB_LOG("audit dwc3 dcfg=%08x dctl=%08x devten=%08x",
	    usb_read32(usb.dwc3, USB_DWC3_DCFG),
	    usb_read32(usb.dwc3, USB_DWC3_DCTL),
	    usb_read32(usb.dwc3, USB_DWC3_DEVTEN));
	dsts = usb_read32(usb.dwc3, USB_DWC3_DSTS);
	USB_LOG("audit dwc3 dsts=%08x speed=%u link=%u gevt=%08x/%08x "
	    "gevtsiz=%08x gevtcnt=%08x",
	    dsts, gta4l_usb_dsts_speed(dsts),
	    gta4l_usb_dsts_link(dsts),
	    usb_read32(usb.dwc3, USB_DWC3_GEVNTADRLO),
	    usb_read32(usb.dwc3, USB_DWC3_GEVNTADRHI),
	    usb_read32(usb.dwc3, USB_DWC3_GEVNTSIZ),
	    usb_read32(usb.dwc3, USB_DWC3_GEVNTCOUNT));
	USB_LOG("audit qscratch general=%08x hs=%08x ss=%08x",
	    usb_read32(usb.qs, USB_QSCRATCH_GENERAL_CFG),
	    usb_read32(usb.qs, USB_SCRATCH_HS_PHY_CTRL),
	    usb_read32(usb.qs, USB_SCRATCH_SS_PHY_CTRL));
}

static void
usb_audit_qusb2(void)
{
	uint32_t ahb = usb_read32(usb.gcc, USB_GCC_AHB2PHY_USB_CFG);
	uint32_t eud;

	if (!gta4l_usb_clk_enabled(ahb)) {
		USB_LOG("audit qusb2 skip ahb2phy=%08x", ahb);
		return;
	}
	eud = usb_read32(usb.eud, 0);
	USB_LOG("audit qusb2 eud=%08x pll_test=%02x tune=%02x u1=%02x "
	    "u2=%02x pwr=%02x autopgm=%02x status=%02x",
	    eud,
	    usb_read32(usb.qusb2, USB_QUSB2_PLL_TEST) & 0xffu,
	    usb_read32(usb.qusb2, USB_QUSB2_PLL_TUNE) & 0xffu,
	    usb_read32(usb.qusb2, USB_QUSB2_PLL_USER_CTL1) & 0xffu,
	    usb_read32(usb.qusb2, USB_QUSB2_PLL_USER_CTL2) & 0xffu,
	    usb_read32(usb.qusb2, USB_QUSB2_PLL_PWR_CTRL) & 0xffu,
	    usb_read32(usb.qusb2, USB_QUSB2_PLL_AUTOPGM_CTL1) & 0xffu,
	    usb_read32(usb.qusb2, USB_QUSB2_PLL_STATUS) & 0xffu);
	USB_LOG("audit qusb2 t1=%02x t2=%02x t3=%02x t4=%02x t5=%02x "
	    "test2=%02x pdown=%02x intr=%02x",
	    usb_read32(usb.qusb2, USB_QUSB2_PORT_TUNE1) & 0xffu,
	    usb_read32(usb.qusb2, USB_QUSB2_PORT_TUNE2) & 0xffu,
	    usb_read32(usb.qusb2, USB_QUSB2_PORT_TUNE3) & 0xffu,
	    usb_read32(usb.qusb2, USB_QUSB2_PORT_TUNE4) & 0xffu,
	    usb_read32(usb.qusb2, USB_QUSB2_PORT_TUNE5) & 0xffu,
	    usb_read32(usb.qusb2, USB_QUSB2_PORT_TEST2) & 0xffu,
	    usb_read32(usb.qusb2, USB_QUSB2_PORT_POWERDOWN) & 0xffu,
	    usb_read32(usb.qusb2, USB_QUSB2_PORT_INTR_CTRL) & 0xffu);
}

static void
usb_audit_smmu(void)
{
	uint32_t scr0;
	uint32_t id0;
	uint32_t id1;
	uint32_t id2;
	uint32_t gfsr;
	uint32_t nsmrg;
	uint32_t index;
	uint32_t found = 0;

	scr0 = usb_read32(usb.smmu, USB_SMMU_SCR0);
	id0 = usb_read32(usb.smmu, USB_SMMU_ID0);
	id1 = usb_read32(usb.smmu, USB_SMMU_ID1);
	id2 = usb_read32(usb.smmu, USB_SMMU_ID2);
	gfsr = usb_read32(usb.smmu, USB_SMMU_GFSR);
	USB_LOG("audit smmu scr0=%08x id0=%08x id1=%08x id2=%08x "
	    "gfsr=%08x gfsynr0=%08x", scr0, id0, id1, id2, gfsr,
	    usb_read32(usb.smmu, USB_SMMU_GFSYNR0));
	nsmrg = id0 & 0xffu;
	if (nsmrg > USB_SMMU_MAX_STREAMS) {
		nsmrg = USB_SMMU_MAX_STREAMS;
	}
	for (index = 0; index < nsmrg; index++) {
		uint32_t smr = usb_read32(usb.smmu, USB_SMMU_SMR(index));
		uint32_t s2cr;

		if ((smr & 0x80000000u) == 0u) {
			continue;
		}
		if ((smr & 0xffffu) != USB_SMMU_STREAM_SID) {
			continue;
		}
		s2cr = usb_read32(usb.smmu, USB_SMMU_S2CR(index));
		USB_LOG("audit smmu smr[%u]=%08x s2cr=%08x type=%u cb=%u",
		    index, smr, s2cr, (s2cr >> 16) & 3u, s2cr & 0xffu);
		found++;
	}
	USB_LOG("audit smmu sid120 matches=%u", found);
}

/* Read-only SMMU dump: every context bank's config, one line each. */
static void
usb_dump_smmu_banks(void)
{
	uint32_t id1 = usb_read32(usb.smmu, USB_SMMU_ID1);
	uint32_t pgshift = (id1 & USB_SMMU_ID1_PAGESIZE) != 0u ? 16u : 12u;
	uint32_t npage = 1u << (((id1 >> 28) &
	    USB_SMMU_ID1_NUMPAGENDXB_MASK) + 1u);
	uint32_t numcb = id1 & USB_SMMU_ID1_NUMCB_MASK;
	uintptr_t gr1 = usb.smmu + (1u << pgshift);
	uintptr_t cb_base = usb.smmu + (npage << pgshift);
	uint32_t bank;

	for (bank = 0; bank < numcb; bank++) {
		uintptr_t cb = cb_base + ((uintptr_t)bank << pgshift);

		USB_LOG("dwc3 smmu bank%u cbar=%08x sctlr=%08x tcr=%08x "
		    "ttbr0=%08x fsr=%08x", bank,
		    usb_read32(gr1, 4u * bank),
		    usb_read32(cb, USB_SMMU_CB_SCTLR),
		    usb_read32(cb, USB_SMMU_CB_TCR),
		    usb_read32(cb, USB_SMMU_CB_TTBR0),
		    usb_read32(cb, USB_SMMU_CB_FSR));
	}
}

static void
usb_dump_smmu_fault(uint32_t bank)
{
	uint32_t id1 = usb_read32(usb.smmu, USB_SMMU_ID1);
	uint32_t pgshift = (id1 & USB_SMMU_ID1_PAGESIZE) != 0u ? 16u : 12u;
	uint32_t npage = 1u << (((id1 >> 28) &
	    USB_SMMU_ID1_NUMPAGENDXB_MASK) + 1u);
	uintptr_t cb = usb.smmu + (npage << pgshift) +
	    ((uintptr_t)bank << pgshift);
	uint32_t far_lo = usb_read32(cb, USB_SMMU_CB_FAR);
	uint32_t far_hi = usb_read32(cb, USB_SMMU_CB_FAR + 4u);

	USB_LOG("dwc3 smmu gfsr=%08x gfsynr=%08x/%08x/%08x",
	    usb_read32(usb.smmu, USB_SMMU_GFSR),
	    usb_read32(usb.smmu, USB_SMMU_GFSYNR0),
	    usb_read32(usb.smmu, USB_SMMU_GFSYNR0 + 4u),
	    usb_read32(usb.smmu, USB_SMMU_GFSYNR0 + 8u));
	USB_LOG("dwc3 smmu cb%u fsr=%08x fsynr0=%08x far=%08x%08x",
	    bank, usb_read32(cb, USB_SMMU_CB_FSR),
	    usb_read32(cb, USB_SMMU_CB_FSYNR0), far_hi, far_lo);
}

static void
usb_audit(void)
{
	int plug;
	int usbin;
	int apsd;
	int apsd_res;
	int typec;
	uint32_t clk;
	uint32_t efuse;
	uint32_t clamp;
	uint32_t eud;

	USB_LOG("audit start");
	usb_audit_gcc();
	usb_audit_dwc3();
	usb_audit_qusb2();
	clk = usb_read32(usb.gcc, USB_GCC_AHB2PHY_USB_CFG);
	if (gta4l_usb_clk_enabled(clk)) {
		eud = usb_read32(usb.eud, 0);
	} else {
		eud = 0xffffffffu;
	}
	USB_LOG("audit pmi");
	(void)usb_pmi_read(&plug, &usbin, &apsd, &apsd_res, &typec);
	USB_LOG("audit pmi plug=%02x usbin=%02x apsd=%02x/%02x tc=%02x",
	    (unsigned)plug, (unsigned)usbin, (unsigned)apsd,
	    (unsigned)apsd_res, (unsigned)typec);
	if (usb.smmu != 0u) {
		usb_audit_smmu();
	}
	USB_LOG("audit aux eud=%08x", eud);
	USB_LOG("audit tcsr-clamp");
	clamp = usb_read32(usb.tcsr, USB_TCSR_CLAMP_OFF);
	USB_LOG("audit clamp=%08x", clamp);
	efuse = usb_read32(usb.efuse, USB_EFUSE_TUNE2_OFF);
	USB_LOG("audit efuse=%08x tune2_raw=%u", efuse,
	    (efuse >> 25) & 0xfu);
	USB_LOG("audit done");
}

static int
usb_branch_enable(uintptr_t gcc, uint32_t offset, int check_halt)
{
	uint32_t before = usb_read32(gcc, offset);
	uint32_t value;
	uint32_t i;

	if ((before & 1u) == 0u) {
		usb_write32(gcc, offset, before | 1u);
		if (check_halt) {
			for (i = 0; i < 250u; i++) {
				value = usb_read32(gcc, offset);
				if ((value & (1u << 31)) == 0u) {
					break;
				}
				IODelay(1);
			}
		} else {
			IODelay(10);
		}
		value = usb_read32(gcc, offset);
		USB_LOG("phy clk off=%x on %08x->%08x", offset, before,
		    value);
		before = value;
	}
	return gta4l_usb_clk_enabled(before);
}

static void
usb_bcr_reset(uintptr_t gcc, uint32_t offset, const char *name)
{
	uint32_t asserted;
	uint32_t released;

	usb_write32(gcc, offset, 1u);
	IODelay(100);
	asserted = usb_read32(gcc, offset);
	usb_write32(gcc, offset, 0u);
	IODelay(100);
	released = usb_read32(gcc, offset);
	USB_LOG("phy bcr %s off=%x assert=%08x release=%08x", name, offset,
	    asserted, released);
}

static int
usb_stage_gcc_phy(void)
{
	static const struct {
		uint32_t offset;
		int check_halt;
	} clks[] = {
		{ USB_GCC_MASTER_CFG, 1 },
		{ USB_GCC_SLEEP_CFG, 1 },
		{ USB_GCC_MOCK_UTMI_CFG, 1 },
		{ USB_GCC_PHY_C0M_AUX_CFG, 1 },
		{ USB_GCC_PHY_PIPE_CFG, 0 },
		{ USB_GCC_SYS_NOC_CFG, 1 },
		{ USB_GCC_CFG_NOC_CFG, 1 },
		{ USB_GCC_AHB2PHY_USB_CFG, 1 },
		{ USB_GCC_CLKREF_CFG, 1 },
	};
	int plug;
	int usbin;
	int apsd;
	int apsd_res;
	int typec;
	uint32_t eud;
	uint32_t initseq;
	uint32_t efuse;
	uint32_t tune2;
	uint32_t i;
	uint32_t status;
	uint32_t locks = 0;

	USB_LOG("phy start");
	if (!usb_pmi_read(&plug, &usbin, &apsd, &apsd_res, &typec)) {
		USB_LOG("phy abort pmi-unavailable");
		return 0;
	}
	USB_LOG("phy pmi plug=%02x apsd=%02x/%02x tc=%02x",
	    (unsigned)plug, (unsigned)apsd, (unsigned)apsd_res,
	    (unsigned)typec);
	if ((plug & USB_PMI632_USBIN_PLUGIN) != 0 &&
	    (apsd & USB_PMI632_APSD_DONE) == 0u) {
		USB_LOG("phy abort apsd-busy plug=%02x apsd=%02x",
		    (unsigned)plug, (unsigned)apsd);
		return 0;
	}
	for (i = 0; i < sizeof(clks) / sizeof(clks[0]); i++) {
		if (!usb_branch_enable(usb.gcc, clks[i].offset,
		    clks[i].check_halt)) {
			USB_LOG("phy abort clk off=%x", clks[i].offset);
			return 0;
		}
	}
	usb_bcr_reset(usb.gcc, USB_GCC_BCR_AHB2PHY, "ahb2phy");
	usb_bcr_reset(usb.gcc, USB_GCC_BCR_USB30, "usb30");
	eud = usb_read32(usb.eud, 0);
	if (eud != 0u) {
		USB_LOG("phy abort eud=%08x", eud);
		return 0;
	}
	usb_write32(usb.tcsr, USB_TCSR_CLAMP_OFF, 0u);
	USB_LOG("phy clamp=%08x", usb_read32(usb.tcsr,
	    USB_TCSR_CLAMP_OFF));
	usb_bcr_reset(usb.gcc, USB_GCC_BCR_QUSB2, "qusb2");
	usb_write32(usb.qusb2, USB_QUSB2_PORT_POWERDOWN,
	    USB_QUSB2_DISABLE);
	USB_LOG("phy pdown=%02x",
	    usb_read32(usb.qusb2, USB_QUSB2_PORT_POWERDOWN) & 0xffu);
	for (i = 0; i < sizeof(usb_qusb2_init_seq) /
	    sizeof(usb_qusb2_init_seq[0]); i++) {
		usb_write32(usb.qusb2, usb_qusb2_init_seq[i].offset,
		    usb_qusb2_init_seq[i].value);
	}
	initseq = usb_read32(usb.qusb2, USB_QUSB2_PORT_TUNE2) & 0xffu;
	efuse = usb_read32(usb.efuse, USB_EFUSE_TUNE2_OFF);
	tune2 = gta4l_usb_qusb2_tune2(efuse,
	    GTA4L_USB_QUSB2_TUNE2_EFUSE_CORRECTION, (uint8_t)initseq);
	usb_write32(usb.qusb2, USB_QUSB2_PORT_TUNE2, tune2);
	USB_LOG("phy seq n=%u tune2 init=%02x efuse=%08x raw=%u final=%02x",
	    (unsigned)(sizeof(usb_qusb2_init_seq) /
	    sizeof(usb_qusb2_init_seq[0])), initseq, efuse,
	    (efuse >> 25) & 0xfu,
	    usb_read32(usb.qusb2, USB_QUSB2_PORT_TUNE2) & 0xffu);
	usb_write32(usb.qusb2, USB_QUSB2_PORT_POWERDOWN,
	    USB_QUSB2_ENABLE);
	IODelay(150);
	usb_write32(usb.qusb2, USB_QUSB2_PLL_TEST, USB_QUSB2_PLL_TEST_SE);
	IODelay(110);
	status = usb_read32(usb.qusb2, USB_QUSB2_PLL_STATUS) & 0xffu;
	if (status & USB_QUSB2_PLL_LOCK) {
		locks = 1;
	}
	USB_LOG("phy pll status=%02x lock=%u pdown=%02x", status, locks,
	    usb_read32(usb.qusb2, USB_QUSB2_PORT_POWERDOWN) & 0xffu);
	if (!locks) {
		USB_LOG("phy abort pll-nolock");
		return 0;
	}
	USB_LOG("phy done");
	return 1;
}

static int
usb_gadget_prepare(void)
{
	uint32_t i;

	if (usb.gadget_ready) {
		return 1;
	}
	if (usb.ctrlbuf == 0) {
		usb.ctrlbuf = IOMallocContiguous(GTA4L_USB_CTRL_BUF_SIZE,
		    4096u, &usb.ctrlphys);
		usb.trbbuf = IOMallocContiguous(GTA4L_USB_TRB_NUM *
		    GTA4L_USB_TRB_STRIDE, 4096u, &usb.trbphys);
		usb.databuf = IOMallocContiguous(GTA4L_USB_DATA_SIZE,
		    4096u, &usb.dataphys);
		if (usb.ctrlbuf == 0 || usb.trbbuf == 0 ||
		    usb.databuf == 0 || usb.ctrlphys == 0 ||
		    usb.trbphys == 0 || usb.dataphys == 0) {
			USB_LOG("enum abort buffer alloc");
			return 0;
		}
		for (i = 0; i < GTA4L_USB_CTRL_BUF_SIZE; i++) {
			((volatile uint8_t *)usb.ctrlbuf)[i] = 0;
		}
		for (i = 0; i < GTA4L_USB_TRB_NUM * GTA4L_USB_TRB_STRIDE;
		    i++) {
			((volatile uint8_t *)usb.trbbuf)[i] = 0;
		}
		for (i = 0; i < GTA4L_USB_DATA_SIZE; i++) {
			((volatile uint8_t *)usb.databuf)[i] = 0;
		}
		FlushPoC_DcacheRegion((vm_offset_t)usb.databuf,
		    GTA4L_USB_DATA_SIZE);
	}
	gta4l_usb_gadget_init(&usb.gadget, &usb_bus, usb.evbuf,
	    usb.evphys, USB_DWC3_EVENT_SIZE, usb.ctrlbuf, usb.ctrlphys,
	    usb.trbbuf, usb.trbphys, usb.databuf, usb.dataphys);
	if (gta4l_usb_gadget_start(&usb.gadget) < 0) {
		USB_LOG("enum abort start");
		return 0;
	}
	usb.gadget_ready = 1;
	USB_LOG("enum armed ctrl=%08x/%08x trb=%08x/%08x",
	    (unsigned)(usb.ctrlphys >> 32), (unsigned)usb.ctrlphys,
	    (unsigned)(usb.trbphys >> 32), (unsigned)usb.trbphys);
	return 1;
}

static int
usb_stage_dwc3(unsigned int mask)
{
	uint32_t reg;
	uint32_t dsts;
	uint32_t last = 0xffffffffu;
	uint32_t i;
	uint32_t seen_hs = 0;
	uint32_t loop;
	int enum_ok = 0;

	USB_LOG("dwc3 start");
	/* QSCRATCH: use the UTMI clock as PIPE clock (dwc3_qcom_select_utmi_clk). */
	reg = usb_rmw(usb.qs, USB_QSCRATCH_GENERAL_CFG, 0u,
	    USB_SCRATCH_PIPE_UTMI_CLK_DIS);
	IOSleep(1);
	reg = usb_rmw(usb.qs, USB_QSCRATCH_GENERAL_CFG, 0u,
	    USB_SCRATCH_PIPE_UTMI_CLK_SEL | USB_SCRATCH_PIPE3_PHYSTATUS_SW);
	IOSleep(1);
	reg = usb_rmw(usb.qs, USB_QSCRATCH_GENERAL_CFG,
	    USB_SCRATCH_PIPE_UTMI_CLK_DIS, 0u);
	USB_LOG("dwc3 qscratch general=%08x", reg);
	/* VBUS override only when PMI632 reports USBIN plug and APSD done. */
	{
		int plug;
		int usbin;
		int apsd;
		int apsd_res;
		int typec;
		int pmi_ok;
		int vbus_ok;

		pmi_ok = usb_pmi_read(&plug, &usbin, &apsd, &apsd_res,
		    &typec);
		vbus_ok = pmi_ok &&
		    (plug & USB_PMI632_USBIN_PLUGIN) != 0 &&
		    (apsd & USB_PMI632_APSD_DONE) != 0;
		if (vbus_ok) {
			(void)usb_rmw(usb.qs, USB_SCRATCH_SS_PHY_CTRL, 0u,
			    USB_SCRATCH_LANE0_PWR_PRESENT);
			(void)usb_rmw(usb.qs, USB_SCRATCH_HS_PHY_CTRL, 0u,
			    USB_SCRATCH_UTMI_OTG_VBUS_VALID |
			    USB_SCRATCH_SW_SESSVLD_SEL);
		} else {
			(void)usb_rmw(usb.qs, USB_SCRATCH_SS_PHY_CTRL,
			    USB_SCRATCH_LANE0_PWR_PRESENT, 0u);
			(void)usb_rmw(usb.qs, USB_SCRATCH_HS_PHY_CTRL,
			    USB_SCRATCH_UTMI_OTG_VBUS_VALID |
			    USB_SCRATCH_SW_SESSVLD_SEL, 0u);
		}
		USB_LOG("dwc3 vbus=%d plug=%02x apsd=%02x hs=%08x ss=%08x",
		    vbus_ok, (unsigned)plug, (unsigned)apsd,
		    usb_read32(usb.qs, USB_SCRATCH_HS_PHY_CTRL),
		    usb_read32(usb.qs, USB_SCRATCH_SS_PHY_CTRL));
	}
	reg = usb_read32(usb.dwc3, USB_DWC3_GSNPSID);
	USB_LOG("dwc3 id=%08x", reg);
	if ((reg & 0xffff0000u) != 0x55330000u) {
		USB_LOG("dwc3 abort bad-id");
		return 0;
	}
	if (usb.evbuf == 0) {
		usb.evbuf = IOMallocContiguous(USB_DWC3_EVENT_SIZE, 4096u,
		    &usb.evphys);
		if (usb.evbuf == 0 || usb.evphys == 0) {
			USB_LOG("dwc3 abort event-buffer alloc");
			return 0;
		}
		for (i = 0; i < USB_DWC3_EVENT_SIZE; i++) {
			((volatile uint8_t *)usb.evbuf)[i] = 0;
		}
		/* Clean the zeroing stores before the controller owns it. */
		FlushPoC_DcacheRegion((vm_offset_t)usb.evbuf,
		    USB_DWC3_EVENT_SIZE);
	}
	USB_LOG("dwc3 evbuf=%p phys=%08x/%08x", usb.evbuf,
	    (unsigned)(usb.evphys >> 32),
	    (unsigned)(usb.evphys & 0xffffffffu));
	/* SMMU is read-only here: the Gen 87 S2CR bypass write was trapped to
	 * FAULT by TZ. Dump every context bank before start and check the
	 * fault registers and event count after the link comes up. */
	if (usb.smmu != 0u) {
		usb_dump_smmu_banks();
	}
	/* Core soft reset (device side). */
	(void)usb_rmw(usb.dwc3, USB_DWC3_DCTL, 0u, USB_DWC3_DCTL_CSFTRST);
	loop = 0;
	for (i = 0; i < 1000u; i++) {
		reg = usb_read32(usb.dwc3, USB_DWC3_DCTL);
		if ((reg & USB_DWC3_DCTL_CSFTRST) == 0u) {
			loop = 1;
			break;
		}
		IODelay(1);
	}
	USB_LOG("dwc3 reset dctl=%08x ok=%u", reg, loop);
	if (!loop) {
		USB_LOG("dwc3 abort reset-timeout");
		return 0;
	}
	/* UTMI 8-bit PHY interface, HS reference clock scheme. */
	reg = usb_rmw(usb.dwc3, USB_DWC3_GUSB2PHYCFG,
	    USB_DWC3_GUSB2PHYCFG_SUSPHY |
	    USB_DWC3_GUSB2PHYCFG_ENBLSLPM |
	    USB_DWC3_GUSB2PHYCFG_ULPI_UTMI |
	    USB_DWC3_GUSB2PHYCFG_PHYIF_MASK |
	    USB_DWC3_GUSB2PHYCFG_USBTRDTIM_MASK,
	    USB_DWC3_GUSB2PHYCFG_UTMI8_TRDTIM);
	USB_LOG("dwc3 g2cfg=%08x", reg);
	reg = usb_rmw(usb.dwc3, USB_DWC3_GCTL,
	    USB_DWC3_GCTL_PRTCAP_MASK, USB_DWC3_GCTL_PRTCAP_DEVICE);
	USB_LOG("dwc3 gctl=%08x", reg);
	usb_write32(usb.dwc3, USB_DWC3_GEVNTADRLO,
	    (uint32_t)(usb.evphys & 0xffffffffu));
	usb_write32(usb.dwc3, USB_DWC3_GEVNTADRHI,
	    (uint32_t)(usb.evphys >> 32));
	usb_write32(usb.dwc3, USB_DWC3_GEVNTSIZ, USB_DWC3_EVENT_SIZE);
	reg = usb_read32(usb.dwc3, USB_DWC3_GEVNTCOUNT);
	usb_write32(usb.dwc3, USB_DWC3_GEVNTCOUNT, reg);
	reg = usb_rmw(usb.dwc3, USB_DWC3_DCFG,
	    USB_DWC3_DCFG_SPEED_MASK | USB_DWC3_DCFG_DEVADDR_MASK, 0u);
	USB_LOG("dwc3 dcfg=%08x gevt=%08x/%08x siz=%08x", reg,
	    usb_read32(usb.dwc3, USB_DWC3_GEVNTADRLO),
	    usb_read32(usb.dwc3, USB_DWC3_GEVNTADRHI),
	    usb_read32(usb.dwc3, USB_DWC3_GEVNTSIZ));
	if ((mask & GTA4L_USB_STAGE_ENUM) != 0u) {
		enum_ok = usb_gadget_prepare();
	}
	/* Start the device controller (DCTL.RunStop=1). */
	reg = usb_read32(usb.dwc3, USB_DWC3_DCTL);
	reg &= ~USB_DWC3_DCTL_KEEP_CONNECT;
	reg |= USB_DWC3_DCTL_RUN_STOP;
	usb_write32(usb.dwc3, USB_DWC3_DCTL, reg);
	loop = 0;
	for (i = 0; i < 2000u; i++) {
		dsts = usb_read32(usb.dwc3, USB_DWC3_DSTS);
		if ((dsts & USB_DWC3_DSTS_DEVCTRLHLT) == 0u) {
			loop = 1;
			break;
		}
		IODelay(1);
	}
	USB_LOG("dwc3 run dctl=%08x dsts=%08x halt=%u",
	    usb_read32(usb.dwc3, USB_DWC3_DCTL),
	    usb_read32(usb.dwc3, USB_DWC3_DSTS), loop);
	for (i = 0; i < 1500u; i++) {
		dsts = usb_read32(usb.dwc3, USB_DWC3_DSTS);
		if (dsts != last) {
			USB_LOG("dwc3 dsts=%08x speed=%u link=%u", dsts,
			    gta4l_usb_dsts_speed(dsts),
			    gta4l_usb_dsts_link(dsts));
			last = dsts;
		}
		if (gta4l_usb_dsts_is_hs(dsts)) {
			seen_hs = 1;
			break;
		}
		IOSleep(2);
	}
	USB_LOG("dwc3 done hs=%u dsts=%08x", seen_hs,
	    usb_read32(usb.dwc3, USB_DWC3_DSTS));
	if (usb.smmu != 0u) {
		uint32_t evcnt = usb_read32(usb.dwc3, USB_DWC3_GEVNTCOUNT);
		volatile uint32_t *ev = usb.evbuf;

		USB_LOG("dwc3 evcnt=%08x", evcnt);
		USB_LOG("dwc3 ev0=%08x %08x %08x %08x", ev[0], ev[1],
		    ev[2], ev[3]);
		usb_dump_smmu_fault(1u);
	}
	if (enum_ok) {
		USB_LOG("enum poll start state=%u", usb.gadget.state);
		for (i = 0; i < 120000u; i++) {
			(void)gta4l_usb_gadget_poll(&usb.gadget);
			if (usb.gadget.reboot_requested != 0u) {
				usb.gadget.reboot_requested = 0;
				USB_LOG("enum command reboot.recovery");
				(void)gta4l_reset_recovery();
				USB_LOG("enum reboot returned");
			}
			IOSleep(1);
		}
		USB_LOG("enum poll done events=%u setups=%u stalls=%u "
		    "state=%u config=%u", usb.gadget.events, usb.gadget.setups,
		    usb.gadget.stalls, usb.gadget.state, usb.gadget.config);
	}
	return seen_hs;
}

extern void gta4l_usb_native_start(void);

/* U4 native Apple USB stack hardware helpers.  The PHY stage has already
 * reset QUSB2/GCC; this finishes the QSCRATCH UTMI/VBUS select and checks
 * the DWC3 core ID so Gta4lUsbDevice can program the core itself. */
int gta4l_usb_u4_hw_prepare(void);
uint32_t gta4l_usb_u4_read32(uint32_t offset);
void gta4l_usb_u4_write32(uint32_t offset, uint32_t value);
void gta4l_usb_u4_flush(void *addr, uint32_t length);

int
gta4l_usb_u4_hw_prepare(void)
{
	uint32_t reg;
	int plug;
	int usbin;
	int apsd;
	int apsd_res;
	int typec;
	int pmi_ok;
	int vbus_ok;

	if (usb.dwc3 == 0u || usb.qs == 0u) {
		return 0;
	}
	reg = usb_rmw(usb.qs, USB_QSCRATCH_GENERAL_CFG, 0u,
	    USB_SCRATCH_PIPE_UTMI_CLK_DIS);
	IOSleep(1);
	reg = usb_rmw(usb.qs, USB_QSCRATCH_GENERAL_CFG, 0u,
	    USB_SCRATCH_PIPE_UTMI_CLK_SEL | USB_SCRATCH_PIPE3_PHYSTATUS_SW);
	IOSleep(1);
	reg = usb_rmw(usb.qs, USB_QSCRATCH_GENERAL_CFG,
	    USB_SCRATCH_PIPE_UTMI_CLK_DIS, 0u);
	pmi_ok = usb_pmi_read(&plug, &usbin, &apsd, &apsd_res, &typec);
	vbus_ok = pmi_ok &&
	    (plug & USB_PMI632_USBIN_PLUGIN) != 0 &&
	    (apsd & USB_PMI632_APSD_DONE) != 0;
	if (vbus_ok) {
		(void)usb_rmw(usb.qs, USB_SCRATCH_SS_PHY_CTRL, 0u,
		    USB_SCRATCH_LANE0_PWR_PRESENT);
		(void)usb_rmw(usb.qs, USB_SCRATCH_HS_PHY_CTRL, 0u,
		    USB_SCRATCH_UTMI_OTG_VBUS_VALID |
		    USB_SCRATCH_SW_SESSVLD_SEL);
	} else {
		(void)usb_rmw(usb.qs, USB_SCRATCH_SS_PHY_CTRL,
		    USB_SCRATCH_LANE0_PWR_PRESENT, 0u);
		(void)usb_rmw(usb.qs, USB_SCRATCH_HS_PHY_CTRL,
		    USB_SCRATCH_UTMI_OTG_VBUS_VALID |
		    USB_SCRATCH_SW_SESSVLD_SEL, 0u);
	}
	reg = usb_read32(usb.dwc3, USB_DWC3_GSNPSID);
	USB_LOG("u4 hw prepare general=%08x vbus=%d id=%08x", 
	    usb_read32(usb.qs, USB_QSCRATCH_GENERAL_CFG), vbus_ok, reg);
	return (reg & 0xffff0000u) == 0x55330000u;
}

uint32_t
gta4l_usb_u4_read32(uint32_t offset)
{
	return usb_read32(usb.dwc3, offset);
}

void
gta4l_usb_u4_write32(uint32_t offset, uint32_t value)
{
	usb_write32(usb.dwc3, offset, value);
}

void
gta4l_usb_u4_flush(void *addr, uint32_t length)
{
	FlushPoC_DcacheRegion((vm_offset_t)(uintptr_t)addr, length);
}

static void
usb_return_thread(void *arg, wait_result_t wait_result)
{
	uintptr_t seconds = (uintptr_t)arg;

	(void)wait_result;
	IOSleep((unsigned)seconds * 1000u);
	USB_LOG("auto return after %u s", (unsigned)seconds);
	(void)gta4l_reset_recovery();
	USB_LOG("auto return returned");
	thread_terminate(current_thread());
}

static void
usb_thread(void *arg, wait_result_t wait_result)
{
	int mask = (int)(uintptr_t)arg;
	int phy_ok = 0;
	unsigned return_seconds = 0;

	(void)wait_result;
	IOSleep(8000);
	USB_LOG("start mask=0x%x", (unsigned)mask);
	/* Auto-return is a diagnostic control: absent means stay in UniXNU. */
	(void)PE_parse_boot_argn("gta4l-usb-return", &return_seconds,
	    sizeof(return_seconds));
	if (return_seconds != 0u) {
		thread_t return_thread = 0;

		USB_LOG("auto return armed %u s", return_seconds);
		if (kernel_thread_start(usb_return_thread,
		    (void *)(uintptr_t)return_seconds, &return_thread) ==
		    KERN_SUCCESS) {
			thread_deallocate(return_thread);
		}
	}
	if (!usb_map(&usb.gcc, USB_GCC_BASE, USB_GCC_SIZE, "gcc") ||
	    !usb_map(&usb.qusb2, USB_QUSB2_BASE, USB_QUSB2_SIZE, "qusb2") ||
	    !usb_map(&usb.eud, USB_EUD_BASE, 0x1000u, "eud") ||
	    !usb_map(&usb.tcsr, USB_TCSR_CLAMP_BASE, USB_TCSR_CLAMP_SIZE,
	    "tcsr") ||
	    !usb_map(&usb.efuse, USB_EFUSE_BASE, USB_EFUSE_SIZE, "efuse") ||
	    !usb_map(&usb.dwc3, USB_DWC3_BASE, USB_DWC3_SIZE, "dwc3") ||
	    !usb_map(&usb.qs, USB_QSCRATCH_BASE, USB_QSCRATCH_SIZE, "qs")) {
		USB_LOG("done map-fail");
		thread_terminate(current_thread());
	}
	(void)usb_map(&usb.smmu, USB_SMMU_BASE, USB_SMMU_SIZE, "smmu");
	if (mask & GTA4L_USB_STAGE_AUDIT) {
		usb_audit();
	}
	if (mask & GTA4L_USB_STAGE_PHY) {
		phy_ok = usb_stage_gcc_phy();
	}
	if (mask & GTA4L_USB_STAGE_NATIVE) {
		if ((mask & GTA4L_USB_STAGE_PHY) && !phy_ok) {
			USB_LOG("native skip phy-fail");
		} else {
			gta4l_usb_native_start();
		}
	}
	if (mask & GTA4L_USB_STAGE_DWC3) {
		int u4_stack = 1;
		int u4_wanted = 1;

		(void)PE_parse_boot_argn("gta4l-usb-stack",
		    &u4_stack, sizeof(u4_stack));
		u4_wanted = u4_stack != 0;
		if ((mask & GTA4L_USB_STAGE_PHY) && !phy_ok) {
			USB_LOG("dwc3 skip phy-fail");
		} else if (u4_wanted && (mask & GTA4L_USB_STAGE_NATIVE)) {
			USB_LOG("dwc3 skip u4-stack");
		} else {
			(void)usb_stage_dwc3(mask);
		}
	}
	USB_LOG("done mask=0x%x", (unsigned)mask);
	thread_terminate(current_thread());
}

void
gta4l_usb_start(void)
{
	int mask = (int)GTA4L_USB_STAGE_ALL;
	thread_t thread;

	if (usb_started) {
		return;
	}
	if (PE_parse_boot_argn(GTA4L_USB_ARG, &mask, sizeof(mask)) &&
	    mask <= 0) {
		return;
	}
	usb_started = 1;
	mask &= (int)GTA4L_USB_STAGE_ALL;
	if (kernel_thread_start(usb_thread, (void *)(uintptr_t)mask,
	    &thread) != KERN_SUCCESS) {
		kprintf("GTA4L-USB thread=0\n");
		gta4l_log_flush_now();
		return;
	}
	thread_deallocate(thread);
}
