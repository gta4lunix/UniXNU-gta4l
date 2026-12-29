/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host regressions for the actual G1 probe in Gta4lGpuProbe.c against
 * simulated GCC/QFPROM/GPUCC/SMMU/KGSL windows. */
#define _POSIX_C_SOURCE 200809L
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "Gta4lGpuProbe.c"

static unsigned checks;
#define CHECK(x) do { \
	if (!(x)) { \
		fprintf(stderr, "%s:%d: %s\n%s", __FILE__, __LINE__, #x, \
		    log_text); \
		exit(1); \
	} \
	checks++; \
} while (0)

static char log_text[65536];
static size_t log_used;

struct fake_block {
	const char *name;
	uint32_t base;
	uint32_t size;
	uint8_t *mem;
	uint8_t *snapshot;
	unsigned maps;
	unsigned unmaps;
};

static struct fake_block blocks[] = {
	{ "gcc", GTA4L_GPU_GCC_BASE, GTA4L_GPU_GCC_SIZE, NULL, NULL, 0, 0 },
	{ "qfprom", GTA4L_GPU_QFPROM_BASE, GTA4L_GPU_QFPROM_SIZE, NULL, NULL,
	    0, 0 },
	{ "gpucc", GTA4L_GPU_GPUCC_BASE, GTA4L_GPU_GPUCC_SIZE, NULL, NULL, 0,
	    0 },
	{ "smmu", GTA4L_GPU_SMMU_BASE, GTA4L_GPU_SMMU_SIZE, NULL, NULL, 0, 0 },
	{ "kgsl", GTA4L_GPU_KGSL_BASE, GTA4L_GPU_KGSL_SIZE, NULL, NULL, 0, 0 },
};
#define BLOCK_COUNT (sizeof(blocks) / sizeof(blocks[0]))
enum { GCC, QFPROM, GPUCC, SMMU, KGSL };

static unsigned bad_maps;
static unsigned bringup_mode;
static unsigned boot_arg_present;
static unsigned boot_arg_value;
static unsigned threads_started;

int
kprintf(const char *format, ...)
{
	va_list args;
	int written;

	va_start(args, format);
	written = vsnprintf(log_text + log_used, sizeof(log_text) - log_used,
	    format, args);
	va_end(args);
	if (written > 0) {
		log_used += (size_t)written;
		if (log_used >= sizeof(log_text)) {
			log_used = sizeof(log_text) - 1u;
		}
	}
	return written;
}

void
gta4l_log_flush_now(void)
{
}

/* The G2/G3 rungs live in Gta4lGpuBringup.c (test-gta4l-gpu-bringup.c). */
void
gta4l_gpu_bringup_run(unsigned int mode)
{
	bringup_mode = mode;
}

void
IOSleep(unsigned int milliseconds)
{
	(void)milliseconds;
}

thread_t
current_thread(void)
{
	return (thread_t)0x1;
}

void
thread_terminate(thread_t thread)
{
	(void)thread;
}

void
thread_deallocate(thread_t thread)
{
	(void)thread;
}

/* Runs the probe synchronously. */
kern_return_t
kernel_thread_start(void (*start)(void *, wait_result_t), void *arg,
    thread_t *thread)
{
	threads_started++;
	*thread = (thread_t)0x2;
	start(arg, 0);
	return KERN_SUCCESS;
}

int
PE_parse_boot_argn(const char *arg, void *value, int max_len)
{
	if (strcmp(arg, "gta4l-gpu") != 0 || boot_arg_present == 0u ||
	    max_len != (int)sizeof(unsigned)) {
		return 0;
	}
	memcpy(value, &boot_arg_value, sizeof(unsigned));
	return 1;
}

vm_offset_t
ml_io_map_unmappable(vm_offset_t phys, vm_size_t size, unsigned int flags)
{
	size_t i;

	if (flags != 7u) {
		bad_maps++;
		return 0;
	}
	for (i = 0u; i < BLOCK_COUNT; i++) {
		if (phys >= blocks[i].base &&
		    phys + size <= (uint64_t)blocks[i].base + blocks[i].size) {
			blocks[i].maps++;
			return (vm_offset_t)(blocks[i].mem +
			    (phys - blocks[i].base));
		}
	}
	bad_maps++;
	return 0;
}

void
ml_io_unmap(vm_offset_t va, vm_size_t size)
{
	size_t i;

	for (i = 0u; i < BLOCK_COUNT; i++) {
		uintptr_t start = (uintptr_t)blocks[i].mem;

		if (va >= start && va + size <= start + blocks[i].size) {
			blocks[i].unmaps++;
			return;
		}
	}
	bad_maps++;
}

static void
set32(int block, uint32_t offset, uint32_t value)
{
	memcpy(blocks[block].mem + offset, &value, sizeof(value));
}
#define SET(block, offset, value) set32((block), (offset), (value))

static void
reset_hardware(void)
{
	size_t i;

	for (i = 0u; i < BLOCK_COUNT; i++) {
		if (blocks[i].mem == NULL) {
			blocks[i].mem = malloc(blocks[i].size);
			blocks[i].snapshot = malloc(blocks[i].size);
			if (blocks[i].mem == NULL || blocks[i].snapshot == NULL) {
				abort();
			}
		}
		/* Poison: an unpowered window that is read shows up in logs. */
		memset(blocks[i].mem, 0xa5, blocks[i].size);
		blocks[i].maps = 0u;
		blocks[i].unmaps = 0u;
	}
	/* Every GCC/GPUCC branch off by default. */
	SET(GCC, GTA4L_GPU_GCC_GPU_CFG_AHB_CBCR, 0x80000000u);
	SET(GCC, GTA4L_GPU_GCC_GPU_MEMNOC_GFX_CBCR, 0x80000000u);
	SET(GCC, GTA4L_GPU_GCC_GPU_SNOC_DVM_GFX_CBCR, 0x80000000u);
	SET(GCC, GTA4L_GPU_GCC_QMIP_GPU_CFG_AHB_CBCR, 0x80000000u);
	SET(GCC, GTA4L_GPU_GCC_GPU_THROTTLE_CORE_CBCR, 0x80000000u);
	SET(GCC, GTA4L_GPU_GCC_GPU_IREF_CBCR, 0x80000000u);
	SET(GCC, GTA4L_GPU_GCC_BIMC_GPU_AXI_CBCR, 0x80000000u);
	SET(GCC, GTA4L_GPU_GCC_APCS_CLOCK_BRANCH_ENA, 0u);
	SET(GCC, GTA4L_GPU_GCC_APCS_CLOCK_BRANCH_ENA_2, 0u);
	/* Fuse 200 (bin 2) in the upper half of word 0x6004. */
	SET(QFPROM, GTA4L_GPU_QFPROM_SPEED_WORD, (200u << 5) << 16 | 0x1234u);
	log_used = 0u;
	log_text[0] = '\0';
	bad_maps = 0u;
	threads_started = 0u;
	bringup_mode = 0u;
	gta4l_gpu_probe_ran = 0;
}

static void
power_gpucc(int cx, int gx, int smmu_clocks)
{
	static const uint32_t branches[] = {
		GTA4L_GPU_CC_CXO_AON_CBCR, GTA4L_GPU_CC_GX_GFX3D_CBCR,
		GTA4L_GPU_CC_GX_CXO_CBCR, GTA4L_GPU_CC_AHB_CBCR,
		GTA4L_GPU_CC_CRC_AHB_CBCR, GTA4L_GPU_CC_CX_SNOC_DVM_CBCR,
		GTA4L_GPU_CC_SLEEP_CBCR, GTA4L_GPU_CC_CX_GMU_CBCR,
		GTA4L_GPU_CC_CXO_CBCR, GTA4L_GPU_CC_CX_GFX3D_CBCR,
		GTA4L_GPU_CC_HLOS1_VOTE_SMMU_CBCR,
	};
	const uint32_t locked = GTA4L_GPU_PLL_MODE_LOCK_DET |
	    GTA4L_GPU_PLL_MODE_RESET_N | GTA4L_GPU_PLL_MODE_BYPASSNL |
	    GTA4L_GPU_PLL_MODE_OUTCTRL;
	size_t i;

	SET(GCC, GTA4L_GPU_GCC_GPU_CFG_AHB_CBCR, 0x1u);
	memset(blocks[GPUCC].mem, 0, blocks[GPUCC].size);
	for (i = 0u; i < sizeof(branches) / sizeof(branches[0]); i++) {
		SET(GPUCC, branches[i], 0x80000000u);
	}
	SET(GPUCC, GTA4L_GPU_CC_PLL0 + GTA4L_GPU_PLL_MODE, locked);
	SET(GPUCC, GTA4L_GPU_CC_PLL0 + GTA4L_GPU_PLL_L_VAL, GTA4L_GPU_PLL0_L);
	SET(GPUCC, GTA4L_GPU_CC_PLL0 + GTA4L_GPU_PLL_ALPHA_VAL_U,
	    GTA4L_GPU_PLL0_ALPHA_U);
	SET(GPUCC, GTA4L_GPU_CC_PLL0 + GTA4L_GPU_PLL_USER_CTL,
	    GTA4L_GPU_PLL_USER_ALPHA_EN);
	SET(GPUCC, GTA4L_GPU_CC_PLL1 + GTA4L_GPU_PLL_MODE, locked);
	SET(GPUCC, GTA4L_GPU_CC_PLL1 + GTA4L_GPU_PLL_L_VAL, GTA4L_GPU_PLL1_L);
	SET(GPUCC, GTA4L_GPU_CC_PLL1 + GTA4L_GPU_PLL_ALPHA_VAL,
	    GTA4L_GPU_PLL1_ALPHA);
	SET(GPUCC, GTA4L_GPU_CC_PLL1 + GTA4L_GPU_PLL_ALPHA_VAL_U,
	    GTA4L_GPU_PLL1_ALPHA_U);
	SET(GPUCC, GTA4L_GPU_CC_PLL1 + GTA4L_GPU_PLL_USER_CTL,
	    GTA4L_GPU_PLL_USER_ALPHA_EN);
	SET(GPUCC, GTA4L_GPU_CC_GX_GFX3D_CMD_RCGR + GTA4L_GPU_RCG_CFG,
	    (3u << 8) | 3u);
	SET(GPUCC, GTA4L_GPU_CC_GMU_CMD_RCGR + GTA4L_GPU_RCG_CFG,
	    (5u << 8) | 5u);
	if (cx) {
		SET(GPUCC, GTA4L_GPU_CC_CX_GDS_HW_CTRL, GTA4L_GPU_GDSC_PWR_ON);
		SET(GPUCC, GTA4L_GPU_CC_AHB_CBCR, 0x1u);
		SET(GPUCC, GTA4L_GPU_CC_CX_GMU_CBCR, 0x1u);
		SET(GPUCC, GTA4L_GPU_CC_CXO_CBCR, 0x1u);
	}
	if (gx) {
		SET(GPUCC, GTA4L_GPU_CC_GX_GDSCR, GTA4L_GPU_GDSC_PWR_ON);
		SET(GPUCC, GTA4L_GPU_CC_GX_GFX3D_CBCR, 0x1u);
		SET(GCC, GTA4L_GPU_GCC_BIMC_GPU_AXI_CBCR, 0x1u);
	}
	if (smmu_clocks) {
		SET(GPUCC, GTA4L_GPU_CC_HLOS1_VOTE_SMMU_CBCR, 0x1u);
		SET(GCC, GTA4L_GPU_GCC_GPU_MEMNOC_GFX_CBCR, 0x1u);
		SET(GCC, GTA4L_GPU_GCC_GPU_SNOC_DVM_GFX_CBCR, 0x1u);
	}
}

static void
program_smmu(int matching)
{
	const uint32_t id0 = (1u << 30) | (1u << 29) | (1u << 28) |
	    (1u << 27) | (8u << 16) | 16u;
	const uint32_t id1 = (2u << 28) | 8u;
	const uint32_t id2 = (1u << 12) | (1u << 8) | (1u << 4) | 1u;
	uint32_t i;

	memset(blocks[SMMU].mem, 0, blocks[SMMU].size);
	SET(SMMU, GTA4L_GPU_SMMU_REG_ID0, id0);
	SET(SMMU, GTA4L_GPU_SMMU_REG_ID1, id1);
	SET(SMMU, GTA4L_GPU_SMMU_REG_ID2, id2);
	for (i = 0u; i < 16u; i++) {
		SET(SMMU, GTA4L_GPU_SMMU_REG_S2CR(i), 0x00020000u);
	}
	if (matching) {
		SET(SMMU, GTA4L_GPU_SMMU_REG_SMR(3),
		    GTA4L_GPU_SMMU_SMR_VALID | (1u << 16));
		SET(SMMU, GTA4L_GPU_SMMU_REG_S2CR(3), 0x00000002u);
		SET(SMMU, 0x8000u + 2u * 0x1000u + GTA4L_GPU_SMMU_CB_SCTLR,
		    0x00000067u);
		SET(SMMU, 0x8000u + 2u * 0x1000u + GTA4L_GPU_SMMU_CB_TTBR0,
		    0x12345000u);
	}
	SET(SMMU, GTA4L_GPU_SMMU_REG_SMR(5), GTA4L_GPU_SMMU_SMR_VALID | 0x1a0u);
}

static void
snapshot_all(void)
{
	size_t i;

	for (i = 0u; i < BLOCK_COUNT; i++) {
		memcpy(blocks[i].snapshot, blocks[i].mem, blocks[i].size);
	}
}

/* The probe must never store to any simulated register window and must
 * unmap every mapping it made. */
static void
check_untouched(void)
{
	size_t i;

	CHECK(bad_maps == 0u);
	for (i = 0u; i < BLOCK_COUNT; i++) {
		CHECK(memcmp(blocks[i].snapshot, blocks[i].mem,
		    blocks[i].size) == 0);
		CHECK(blocks[i].maps == blocks[i].unmaps);
	}
}

static void
run_probe(unsigned mode)
{
	boot_arg_present = 1u;
	boot_arg_value = mode;
	snapshot_all();
	gta4l_gpu_probe_start();
	check_untouched();
}

static int
logged(const char *needle)
{
	return strstr(log_text, needle) != NULL;
}

static void
test_gating(void)
{
	/* Boot argument absent, zero or unsupported: nothing runs. */
	reset_hardware();
	boot_arg_present = 0u;
	gta4l_gpu_probe_start();
	CHECK(threads_started == 0u && log_used == 0u);
	reset_hardware();
	run_probe(0u);
	CHECK(threads_started == 0u && log_used == 0u);
	reset_hardware();
	run_probe(7u);
	CHECK(threads_started == 0u);
	CHECK(logged("GTA4L-GPU unsupported mode=7"));
	CHECK(blocks[GCC].maps == 0u);
}

static void
test_all_off(void)
{
	reset_hardware();
	run_probe(1u);
	CHECK(threads_started == 1u);
	CHECK(logged("GTA4L-GPU start mode=1 probe=g1-readonly "
	    "chip=0x06010000 zap=0x55615000+0x2000 pas=13"));
	CHECK(logged("gcc gpu-cfg-ahb off=0x36004 map=1 cbcr=80000000 en=0 "
	    "run=0"));
	CHECK(gta4l_gpu_probe_supported_hw == 4u);
	CHECK(logged("qfprom word@0x6004=19001234 fuse=200 bin=2 known=1 "
	    "supp-hw=0x4 opps=7 max-hz=950000000"));
	CHECK(logged("gpucc skipped need=0x1"));
	CHECK(logged("smmu skipped need=0x3"));
	CHECK(logged("core skipped need=0x3"));
	/* TrustZone is not reachable on the host; the PAS query is skipped. */
	CHECK(logged("tz pas-supported id=13 skipped=info-unavailable"));
	CHECK(logged("done gcc-write=0 gpucc-write=0 smmu-write=0 rpm-write=0 "
	    "zap-load=0"));
	/* GCC registers are read one 4 KiB page at a time. */
	CHECK(blocks[GCC].maps == 9u);
	CHECK(blocks[QFPROM].maps == 1u);
	CHECK(blocks[GPUCC].maps == 0u);
	CHECK(blocks[SMMU].maps == 0u);
	CHECK(blocks[KGSL].maps == 0u);
	CHECK(!logged("a5a5a5a5"));

	/* A second start in the same boot does nothing. */
	log_used = 0u;
	log_text[0] = '\0';
	run_probe(1u);
	CHECK(threads_started == 1u && log_used == 0u);
}

static void
test_gpucc_only(void)
{
	reset_hardware();
	power_gpucc(0, 0, 0);
	run_probe(1u);
	CHECK(blocks[GPUCC].maps == 1u);
	CHECK(blocks[SMMU].maps == 0u);
	CHECK(blocks[KGSL].maps == 0u);
	CHECK(logged("gpucc pll0 mode=80000007 l=0x3e"));
	CHECK(logged("hz=1200000000"));
	CHECK(logged("hz=639999999"));
	CHECK(logged("gpucc rcg gfx3d on=1 src=3 div=3 hz=319999999 "
	    "gmu on=1 src=5 div=5 hz=200000000"));
	CHECK(logged("gpucc gdsc cx=00000000 cx-hw=00000000 on=0"));
	CHECK(logged("smmu skipped need=0x7c"));
	CHECK(logged("core skipped need=0xfac"));
}

static void
test_smmu_powered(void)
{
	reset_hardware();
	power_gpucc(1, 0, 1);
	program_smmu(1);
	run_probe(1u);
	CHECK(blocks[SMMU].maps == 1u);
	CHECK(blocks[KGSL].maps == 0u);
	CHECK(logged("smmu-layout status=0 valid=1 smr=16 cb=8 s2cb=0 irpt=8 "
	    "pgshift=12 numpage=8 ias=36 oas=36 ubs=36 s1=1 s2=1 4k=1 "
	    "exids=0"));
	CHECK(logged("smmu-match index=3 smr=80010000 s2cr=00000002 sid0=1 "
	    "sid1=1 type=0 cb=2"));
	CHECK(logged("smmu-cb cb=2 cbar=00000000 cba2r=00000000 "
	    "sctlr=00000067"));
	CHECK(logged("ttbr0=0x12345000"));
	CHECK(logged("smmu-scan valid=2 matches=1"));
	CHECK(logged("core skipped need=0x380"));

	/* No GPU stream programmed: CB0 is still dumped for G2. */
	reset_hardware();
	power_gpucc(1, 0, 1);
	program_smmu(0);
	run_probe(1u);
	CHECK(logged("smmu-scan valid=1 matches=0"));
	CHECK(logged("smmu-cb cb=0 "));
}

static void
test_core_powered(void)
{
	reset_hardware();
	power_gpucc(1, 1, 1);
	program_smmu(1);
	memset(blocks[KGSL].mem, 0, blocks[KGSL].size);
	SET(KGSL, GTA4L_GPU_REG_RBBM_STATUS, 0x00000001u);
	SET(KGSL, GTA4L_GPU_REG_CP_SQE_INSTR_BASE, 0x00400000u);
	SET(KGSL, GTA4L_GPU_REG_CP_SQE_INSTR_BASE + 4u, 0x1u);
	run_probe(1u);
	CHECK(blocks[KGSL].maps == 1u);
	CHECK(logged("core rbbm-status=00000001 rbbm-int0=00000000 "
	    "cp-hw-fault=00000000 sqe-base=0x100400000"));
}

static void
test_handoff(void)
{
	/* Modes 2 and 3 log the full read-only baseline, then hand over. */
	reset_hardware();
	run_probe(3u);
	CHECK(threads_started == 1u);
	CHECK(logged("GTA4L-GPU start mode=3 probe=g1-readonly"));
	CHECK(logged("qfprom word@0x6004="));
	CHECK(logged("GTA4L-GPU g1 baseline done; handing over to g3"));
	CHECK(!logged("done gcc-write=0"));
	CHECK(bringup_mode == 3u);
	reset_hardware();
	run_probe(1u);
	CHECK(bringup_mode == 0u);
	CHECK(logged("done gcc-write=0"));
}

int
main(void)
{
	test_gating();
	test_handoff();
	test_all_off();
	test_gpucc_only();
	test_smmu_powered();
	test_core_powered();
	printf("PASS gta4l gpu adapter (%u checks)\n", checks);
	return 0;
}
