/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Portable gta4l Adreno 610 G2/G3 hardware programs.
 *
 * G2 (gta4l-gpu=2) powers the GPU up and programs adreno_smmu; G3
 * (gta4l-gpu=3) adds the A610 hw_init, the SQE microcode, CP init, the
 * TrustZone ZAP shader and fenced ringbuffer submissions. The register
 * sequences are data: step programs run by gta4l_gpu_run_steps() over a
 * caller-supplied MMIO interface, so the kernel and the host register
 * model execute the same list.
 *
 * Values come from the pinned limonabisi/linux-gta4l hardware contract
 * (65019bff: gpucc-sm6115.c, gcc-sm6115.c, gdsc.c, clk-alpha-pll.c,
 * clk-branch.c, clk-rcg2.c, a6xx_gpu.c hw_init, a6xx_catalog.c a612_hwcg/
 * a630_protect, ubwc_config.c) and Mesa's generated a6xx.xml.h/
 * adreno_pm4.xml.h register offsets. See docs/gpu-audit.md section 9.
 */
#ifndef GTA4L_GPU_HW_H
#define GTA4L_GPU_HW_H

#include <stddef.h>
#include <stdint.h>

#include "Gta4lGpuCore.h"
#include "Gta4lWifiCore.h"

/* ---- Step programs ------------------------------------------------------ */
enum gta4l_gpu_block {
	GTA4L_GPU_BLOCK_GCC = 0,
	GTA4L_GPU_BLOCK_GPUCC = 1,
	GTA4L_GPU_BLOCK_KGSL = 2,
	GTA4L_GPU_BLOCK_GMUW = 3,
	GTA4L_GPU_BLOCK_COUNT = 4
};

enum gta4l_gpu_op {
	GTA4L_GPU_OP_END = 0,
	GTA4L_GPU_OP_WRITE = 1,		/* write value */
	GTA4L_GPU_OP_RMW = 2,		/* (old & ~mask) | value */
	GTA4L_GPU_OP_POLL = 3,		/* until (read & mask) == value */
	GTA4L_GPU_OP_DELAY = 4,		/* wait arg microseconds */
	GTA4L_GPU_OP_SKIP_IF = 5,	/* (read & mask) == value: skip arg */
	GTA4L_GPU_OP_READ = 6		/* posting read */
};

struct gta4l_gpu_step {
	uint8_t op;
	uint8_t block;
	uint16_t reserved;
	uint32_t offset;	/* byte offset inside the block */
	uint32_t mask;
	uint32_t value;
	uint32_t arg;		/* poll timeout (us), delay (us) or skip count */
	const char *name;
};

struct gta4l_gpu_mmio {
	void *context;
	uint32_t (*read32)(void *context, uint32_t block, uint32_t offset);
	void (*write32)(void *context, uint32_t block, uint32_t offset,
	    uint32_t value);
	void (*delay_us)(void *context, uint32_t microseconds);
};

struct gta4l_gpu_step_result {
	size_t executed;
	size_t skipped;
	size_t failed_index;	/* valid when the run fails */
	uint32_t last_value;	/* last value read by the failing poll */
};

/* Runs steps until GTA4L_GPU_OP_END or count. Returns GTA4L_GPU_OK or
 * GTA4L_GPU_INVALID (bad step) or GTA4L_GPU_TIMEOUT (poll failed). */
#define GTA4L_GPU_TIMEOUT (-3)
int gta4l_gpu_run_steps(const struct gta4l_gpu_mmio *mmio,
    const struct gta4l_gpu_step *steps, size_t count,
    struct gta4l_gpu_step_result *result);

/* G2 power-up: GCC GPU votes and branches, GPUCC PLL configuration, CX
 * GDSC, CX clocks, GMU RCG 200 MHz, GX GDSC (reset + clamp release), PLL1
 * enable and gfx3d RCG at the universal 320 MHz OPP. */
const struct gta4l_gpu_step *gta4l_gpu_power_program(size_t *count);
/* G3 static A610 hw_init (a6xx_gpu.c hw_init up to adreno_hw_init). */
const struct gta4l_gpu_step *gta4l_gpu_hwinit_program(size_t *count);

/* GMU-wrapper registers are addressed from the KGSL base:
 * byte = (dword << 2) - (0x0596a000 - 0x05900000). */
#define GTA4L_GPU_GMUW_OFFSET(dword) (((uint32_t)(dword) << 2) - 0x6a000u)
#define GTA4L_GPU_KGSL_REG(dword) ((uint32_t)(dword) << 2)

/* Universal G2 operating point (all speed bins, VDDCX low_svs). */
#define GTA4L_GPU_G2_GFX3D_HZ 320000000u
#define GTA4L_GPU_G2_GFX3D_CFG ((3u << 8) | 3u)
#define GTA4L_GPU_G2_GMU_CFG ((5u << 8) | 5u)

/* ---- A6xx registers used by G2/G3 (dword offsets) ---------------------- */
#define GTA4L_A6XX_RBBM_GBIF_HALT 0x0016u
#define GTA4L_A6XX_RBBM_INTERFACE_HANG_INT_CNTL 0x001fu
#define GTA4L_A6XX_RBBM_GBIF_CLIENT_QOS_CNTL 0x0011u
#define GTA4L_A6XX_RBBM_INT_CLEAR_CMD 0x0037u
#define GTA4L_A6XX_RBBM_INT_0_MASK 0x0038u
#define GTA4L_A6XX_RBBM_CLOCK_CNTL 0x00aeu
#define GTA4L_A6XX_RBBM_INT_0_STATUS 0x0201u
#define GTA4L_A6XX_RBBM_STATUS 0x0210u
#define GTA4L_A6XX_RBBM_STATUS3 0x0213u
#define GTA4L_A6XX_RBBM_PERFCTR_CNTL 0x0500u
#define GTA4L_A6XX_RBBM_PERFCTR_GPU_BUSY_MASKED 0x050bu
#define GTA4L_A6XX_RBBM_NC_MODE_CNTL 0x0534u
#define GTA4L_A6XX_CP_RB_BASE 0x0800u
#define GTA4L_A6XX_CP_RB_CNTL 0x0802u
#define GTA4L_A6XX_CP_RB_RPTR_ADDR 0x0804u
#define GTA4L_A6XX_CP_RB_RPTR 0x0806u
#define GTA4L_A6XX_CP_RB_WPTR 0x0807u
#define GTA4L_A6XX_CP_SQE_CNTL 0x0808u
#define GTA4L_A6XX_CP_HW_FAULT 0x0821u
#define GTA4L_A6XX_CP_INTERRUPT_STATUS 0x0823u
#define GTA4L_A6XX_CP_STATUS_1 0x0825u
#define GTA4L_A6XX_CP_SQE_INSTR_BASE 0x0830u
#define GTA4L_A6XX_CP_ADDR_MODE_CNTL 0x0842u
#define GTA4L_A6XX_CP_PROTECT_CNTL 0x084fu
#define GTA4L_A6XX_CP_PROTECT(i) (0x0850u + (uint32_t)(i))
#define GTA4L_A6XX_CP_SCRATCH(i) (0x0883u + (uint32_t)(i))
#define GTA4L_A6XX_CP_ROQ_THRESHOLDS_1 0x08c1u
#define GTA4L_A6XX_CP_ROQ_THRESHOLDS_2 0x08c2u
#define GTA4L_A6XX_CP_MEM_POOL_SIZE 0x08c3u
#define GTA4L_A6XX_CP_PERFCTR_CP_SEL(i) (0x08d0u + (uint32_t)(i))
#define GTA4L_A6XX_CP_SQE_STAT_ADDR 0x0908u
#define GTA4L_A6XX_CP_SQE_STAT_DATA 0x0909u
#define GTA4L_A6XX_CP_MEM_POOL_DBG_ADDR 0x090eu
#define GTA4L_A6XX_CP_AHB_CNTL 0x098du
#define GTA4L_A6XX_VSC_ADDR_MODE_CNTL 0x0c01u
#define GTA4L_A6XX_UCHE_ADDR_MODE_CNTL 0x0e00u
#define GTA4L_A6XX_UCHE_MODE_CNTL 0x0e01u
#define GTA4L_A6XX_UCHE_WRITE_RANGE_MAX 0x0e05u
#define GTA4L_A6XX_UCHE_WRITE_THRU_BASE 0x0e07u
#define GTA4L_A6XX_UCHE_TRAP_BASE 0x0e09u
#define GTA4L_A6XX_UCHE_GMEM_RANGE_MIN 0x0e0bu
#define GTA4L_A6XX_UCHE_GMEM_RANGE_MAX 0x0e0du
#define GTA4L_A6XX_UCHE_CACHE_WAYS 0x0e17u
#define GTA4L_A6XX_UCHE_FILTER_CNTL 0x0e18u
#define GTA4L_A6XX_UCHE_CLIENT_PF 0x0e19u
#define GTA4L_A6XX_GBIF_QSB_SIDE0 0x3c03u
#define GTA4L_A6XX_GBIF_HALT 0x3c45u
#define GTA4L_A6XX_GRAS_ADDR_MODE_CNTL 0x8601u
#define GTA4L_A6XX_RB_ADDR_MODE_CNTL 0x8e05u
#define GTA4L_A6XX_RB_NC_MODE_CNTL 0x8e08u
#define GTA4L_A6XX_VPC_ADDR_MODE_CNTL 0x9601u
#define GTA4L_A6XX_PC_DBG_ECO_CNTL 0x9e00u
#define GTA4L_A6XX_PC_ADDR_MODE_CNTL 0x9e01u
#define GTA4L_A6XX_VFD_ADDR_MODE_CNTL 0xa601u
#define GTA4L_A6XX_SP_ADDR_MODE_CNTL 0xae01u
#define GTA4L_A6XX_SP_NC_MODE_CNTL 0xae02u
#define GTA4L_A6XX_TPL1_ADDR_MODE_CNTL 0xb601u
#define GTA4L_A6XX_TPL1_NC_MODE_CNTL 0xb604u
#define GTA4L_A6XX_HLSQ_ADDR_MODE_CNTL 0xbe05u
#define GTA4L_A6XX_RBBM_SECVID_TRUST_CNTL 0xf400u
#define GTA4L_A6XX_RBBM_SECVID_TSB_TRUSTED_BASE 0xf800u
#define GTA4L_A6XX_RBBM_SECVID_TSB_TRUSTED_SIZE 0xf802u
#define GTA4L_A6XX_RBBM_SECVID_TSB_CNTL 0xf803u
#define GTA4L_A6XX_RBBM_SECVID_TSB_ADDR_MODE_CNTL 0xf810u
/* GMU wrapper (dword offsets relative to the GPU base). */
#define GTA4L_A6XX_GMU_CX_GMU_POWER_COUNTER_ENABLE 0x1f840u
#define GTA4L_A6XX_GMU_CX_GMU_POWER_COUNTER_SELECT_0 0x1f841u
#define GTA4L_A6XX_GMU_AO_GMU_CGC_MODE_CNTL 0x23b09u
#define GTA4L_A6XX_GMU_AO_GMU_CGC_DELAY_CNTL 0x23b0au
#define GTA4L_A6XX_GMU_AO_GMU_CGC_HYST_CNTL 0x23b0bu
#define GTA4L_A6XX_GMU_AO_GPU_CX_BUSY_MASK 0x23b0eu

#define GTA4L_A610_CLOCK_CNTL_ON 0xaaa8aa82u
#define GTA4L_A610_INT_MASK 0x03d0e242u
#define GTA4L_A6XX_RBBM_STATUS_CP_AHB_BUSY_CX_MASTER 0x00000001u
#define GTA4L_A6XX_RBBM_INT_HANG_DETECT 0x00800000u
#define GTA4L_A6XX_RBBM_INT_CP_HW_ERROR 0x00000200u
/* MSM_GPU_RB_CNTL_DEFAULT (32 KiB ring, 32-byte blocks) | NO_UPDATE. */
#define GTA4L_GPU_RING_BYTES 0x8000u
#define GTA4L_GPU_RB_CNTL 0x0800020cu
#define GTA4L_GPU_UCHE_TRAP_BASE 0x0001fffffffff000ull
#define GTA4L_A630_PROTECT_COUNT 32u

/* ---- PM4 ------------------------------------------------------------------ */
#define GTA4L_PM4_TYPE4 0x40000000u
#define GTA4L_PM4_TYPE7 0x70000000u
#define GTA4L_CP_NOP 16u
#define GTA4L_CP_WAIT_FOR_ME 19u
#define GTA4L_CP_WAIT_FOR_IDLE 38u
#define GTA4L_CP_MEM_WRITE 61u
#define GTA4L_CP_REG_TO_MEM 62u
#define GTA4L_CP_EVENT_WRITE 70u
#define GTA4L_CP_ME_INIT 72u
#define GTA4L_CP_WHERE_AM_I 98u
#define GTA4L_CP_SET_SECURE_MODE 102u
#define GTA4L_CACHE_FLUSH_TS 4u
#define GTA4L_CP_EVENT_WRITE_IRQ 0x80000000u

uint32_t gta4l_pm4_odd_parity(uint32_t value);
uint32_t gta4l_pm4_type4(uint32_t reg, uint32_t count);
uint32_t gta4l_pm4_type7(uint32_t opcode, uint32_t count);

/* Bounded ring writer. Emits fail (and latch overflow) instead of
 * writing past the end; no wrap is attempted in G3. */
struct gta4l_gpu_ring {
	uint32_t *words;
	uint32_t capacity;	/* dwords */
	uint32_t wptr;		/* dwords */
	uint32_t overflow;
};

void gta4l_gpu_ring_init(struct gta4l_gpu_ring *ring, uint32_t *words,
    uint32_t capacity);
int gta4l_gpu_ring_emit(struct gta4l_gpu_ring *ring, const uint32_t *words,
    uint32_t count);
/* Room for count dwords before the ring end. When short, fills the rest of
 * the ring with one CP_NOP (the CP wraps from the end to 0) and restarts at
 * 0; the caller must have drained the CP past the old start. Returns 1 when
 * it wrapped, 0 when no wrap was needed, GTA4L_GPU_INVALID on bad input. */
int gta4l_gpu_ring_reserve(struct gta4l_gpu_ring *ring, uint32_t count);
int gta4l_gpu_emit_indirect(struct gta4l_gpu_ring *ring, uint64_t iova,
    uint32_t dwords);
#define GTA4L_CP_INDIRECT_BUFFER 63u
int gta4l_gpu_emit_me_init(struct gta4l_gpu_ring *ring);
int gta4l_gpu_emit_secure_mode(struct gta4l_gpu_ring *ring, uint32_t on);
int gta4l_gpu_emit_where_am_i(struct gta4l_gpu_ring *ring, uint64_t shadow);
int gta4l_gpu_emit_mem_write(struct gta4l_gpu_ring *ring, uint64_t iova,
    uint32_t value);
int gta4l_gpu_emit_fence(struct gta4l_gpu_ring *ring, uint64_t iova,
    uint32_t seqno);
int gta4l_gpu_emit_reg_to_mem(struct gta4l_gpu_ring *ring, uint32_t reg,
    uint64_t iova);

/* ---- A6xx 2D engine (G3b) ---------------------------------------------------
 * Solid fill of a linear BGRA8 surface with CP_BLIT(BLIT_OP_SCALE), from the
 * pinned Mesa 85fda3b36405 turnip r2d_* / gallium fd6_blitter.cc clear path
 * and the A610 freedreno_devices.py entry (1 CCU, 8 KiB sysmem CCU caches).
 * Register offsets are dwords. */
#define GTA4L_A6XX_GRAS_A2D_BLT_CNTL 0x8400u
#define GTA4L_A6XX_GRAS_A2D_DEST_TL 0x8405u
#define GTA4L_A6XX_GRAS_A2D_DEST_BR 0x8406u
#define GTA4L_A6XX_RB_A2D_BLT_CNTL 0x8c00u
#define GTA4L_A6XX_RB_A2D_PIXEL_CNTL 0x8c01u
#define GTA4L_A6XX_RB_A2D_DEST_BUFFER_INFO 0x8c17u
#define GTA4L_A6XX_RB_A2D_DEST_FLAG_BUFFER_BASE 0x8c20u
#define GTA4L_A6XX_RB_A2D_CLEAR_COLOR_DW0 0x8c2cu
#define GTA4L_A6XX_RB_CCU_CNTL 0x8e07u
#define GTA4L_A6XX_RB_DBG_ECO_CNTL 0x8e04u
#define GTA4L_A6XX_RB_RBP_CNTL 0x8e01u
#define GTA4L_A6XX_SP_A2D_OUTPUT_INFO 0xacc0u
#define GTA4L_FMT6_8_8_8_8_UNORM 48u
#define GTA4L_SWAP_WXYZ 1u
#define GTA4L_CP_BLIT 44u
#define GTA4L_CP_SET_MARKER 101u
#define GTA4L_BLIT_OP_SCALE 3u
#define GTA4L_RM6_BLIT2DSCALE 12u
#define GTA4L_PC_CCU_INVALIDATE_DEPTH 24u
#define GTA4L_PC_CCU_INVALIDATE_COLOR 25u
#define GTA4L_PC_CCU_FLUSH_DEPTH_TS 28u
#define GTA4L_PC_CCU_FLUSH_COLOR_TS 29u
/* A610 sysmem CCU: fast clear off, depth at 0, color at 0x2000 (one 8 KiB
 * depth cache), full cache sizes. */
#define GTA4L_A610_RB_CCU_CNTL_SYSMEM (1u | ((0x2000u >> 12) << 23))
#define GTA4L_A610_RB_DBG_ECO_CNTL 0x04100000u
#define GTA4L_A610_RB_RBP_CNTL 0x00000001u
/* RB/GRAS_A2D_BLT_CNTL: write mask 0xf, FMT6_8_8_8_8_UNORM, R2D_UNORM8,
 * no rotation, solid color. SP_A2D_OUTPUT_INFO: 2D float, same format. */
#define GTA4L_A610_A2D_BLT_CNTL_FILL \
	((0xfu << 20) | (GTA4L_FMT6_8_8_8_8_UNORM << 8) | 0x80u)
#define GTA4L_A610_A2D_OUTPUT_INFO ((0xfu << 12) | (GTA4L_FMT6_8_8_8_8_UNORM << 3))
#define GTA4L_A610_A2D_DEST_INFO_BGRA8 \
	(GTA4L_FMT6_8_8_8_8_UNORM | (GTA4L_SWAP_WXYZ << 10))

int gta4l_gpu_emit_reg_writes(struct gta4l_gpu_ring *ring, uint32_t reg,
    const uint32_t *values, uint32_t count);
int gta4l_gpu_emit_event(struct gta4l_gpu_ring *ring, uint32_t event,
    uint64_t ts_iova);
/* A610 static state the 2D engine depends on (freedreno_devices.py magic
 * and raw magic registers). Emitted once per ring before the first blit. */
int gta4l_gpu_emit_2d_init(struct gta4l_gpu_ring *ring);
/* Fills [x, x+w) x [y, y+h) of a linear BGRA8 surface at dst_iova with the
 * color (r, g, b, a) and flushes the color CCU (timestamps go to ts_iova).
 * dst_iova must be 64-byte aligned, pitch a multiple of 64 bytes. */
int gta4l_gpu_emit_2d_fill(struct gta4l_gpu_ring *ring, uint64_t dst_iova,
    uint32_t pitch, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
    uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint64_t ts_iova);

/* G3b surfaces. */
#define GTA4L_GPU_POOL_SURFACE 0x20000u
#define GTA4L_GPU_SURFACE_W 128u
#define GTA4L_GPU_SURFACE_H 128u
#define GTA4L_GPU_SURFACE_PITCH (GTA4L_GPU_SURFACE_W * 4u)
#define GTA4L_GPU_GOP_BASE 0x5c000000u
#define GTA4L_GPU_GOP_PITCH 4800u
#define GTA4L_GPU_GOP_MAP_BYTES 0x00100000u
#define GTA4L_GPU_GOP_IOVA (GTA4L_GPU_IOVA_BASE + 0x00100000u)

/* ---- adreno_smmu ---------------------------------------------------------- */
#define GTA4L_GPU_SMMU_SMR_GPU \
	(GTA4L_GPU_SMMU_SMR_VALID | ((uint32_t)GTA4L_GPU_SMMU_SID_MASK << 16) | \
	(uint32_t)GTA4L_GPU_SMMU_SID)
/* GPU buffers live in the hardware-verified 8 MiB stage-1 window used by
 * the Wi-Fi W4 table builder; it is inside the A610 4 GiB VA. */
#define GTA4L_GPU_IOVA_BASE GTA4L_WIFI_SMMU_IOVA_BASE
#define GTA4L_GPU_CB_TLBIASID 0x0610u
#define GTA4L_GPU_CB_TLBSYNC 0x07f0u
#define GTA4L_GPU_CB_TLBSTATUS 0x07f4u
#define GTA4L_GPU_CB_MAIR1 0x003cu
#define GTA4L_GPU_CB_FSR_FAULT 0xc00001feu

struct gta4l_gpu_smmu_choice {
	int smr_index;		/* -1 when none */
	int cb;			/* -1 when none */
	uint32_t reused_smr;	/* a matching GPU SMR was found */
	uint32_t cb_busy;	/* CB0 is used by another stream */
};

/* Picks the SMR (an existing GPU match first, else the first invalid
 * one) and context bank 0, which CP_SMMU_TABLE_UPDATE and the TrustZone
 * aperture call address. smr/s2cr hold nsmrg entries. */
int gta4l_gpu_smmu_choose(const struct gta4l_gpu_smmu_id *id,
    const uint32_t *smr, const uint32_t *s2cr,
    struct gta4l_gpu_smmu_choice *choice);

/* The CP fetches the SQE microcode as instruction accesses (hardware run
 * gpu2: CB_FSR 0x408, FSYNR0 0x43, FAR = SQE base), so the GPU pool must
 * not be execute-never; io-pgtable-arm sets XN only for IOMMU_NOEXEC.
 * Clears PXN/UXN on the mapped leaf entries of [iova, iova + bytes) built
 * by gta4l_wifi_smmu_map(). Returns the number of entries changed or -1. */
int gta4l_gpu_smmu_allow_exec(struct gta4l_wifi_smmu_tables *tables,
    uint32_t iova, uint32_t bytes);

/* Invalidates the leaf entries of [iova, iova + bytes); every leaf must be
 * mapped. The caller publishes the table and invalidates the TLB. Same range
 * rules and return value as gta4l_gpu_smmu_allow_exec(). */
int gta4l_gpu_smmu_unmap(struct gta4l_wifi_smmu_tables *tables, uint32_t iova,
    uint32_t bytes);

/* Memory writable at EL0 is implicitly PXN for privileged fetches, and the
 * SQE also takes privileged instruction fetches (hardware run gpu3: CB_FSR
 * 0x408, FSYNR0 0x63 inside the SQE), so its pages are mapped read-only
 * (AP[2]) as Linux maps the MSM_BO_GPU_READONLY microcode BO. Same range
 * rules and return value as gta4l_gpu_smmu_allow_exec(). */
int gta4l_gpu_smmu_set_readonly(struct gta4l_wifi_smmu_tables *tables,
    uint32_t iova, uint32_t bytes);
#define GTA4L_GPU_SMMU_PTE_AP_RDONLY (1ull << 7)

/* Bytes to mount for a FAT volume whose boot sector may claim more
 * sectors than its GPT partition holds (stock apnhlos, hardware run gpu3).
 * Reads past the partition end must still be refused by the caller. */
uint64_t gta4l_gpu_fat_mount_bytes(const uint8_t boot[512],
    uint64_t partition_bytes);

/* TrustZone QCOM_SCM_MP_CP_SMMU_APERTURE_ID for context bank 0. */
#define GTA4L_GPU_SCM_SVC_MP 0x0cu
#define GTA4L_GPU_SCM_MP_CP_SMMU_APERTURE 0x1bu
void gta4l_gpu_scm_smmu_aperture(uint32_t context_bank,
    struct gta4l_wifi_scm_call *call);

/* ---- Firmware ------------------------------------------------------------- */
#define GTA4L_GPU_SQE_NAME "a630_sqe.fw"
#define GTA4L_GPU_SQE_MAX_BYTES 0x8000u
#define GTA4L_GPU_ZAP_MDT_PATH "image/a610_zap.mdt"
#define GTA4L_GPU_ZAP_MAX_META 0x2000u
extern const struct gta4l_wifi_firmware_pin gta4l_gpu_firmware_pins[];
extern const size_t gta4l_gpu_firmware_pin_count;
const struct gta4l_wifi_firmware_pin *gta4l_gpu_firmware_pin_find(
    const char *name);

/* a6xx_ucode_check_version for a630_sqe.fw on the BO view (file minus
 * the first dword): version >= 0x190, or a patched 0xa build with patch
 * level >= 1. Reports whether CP_WHERE_AM_I is supported. */
int gta4l_gpu_sqe_check(const uint8_t *file, size_t bytes,
    uint32_t *version, uint32_t *whereami);

/* ZAP segment file name for an MDT segment index ("a610_zap.bNN"). */
int gta4l_gpu_zap_segment_path(uint32_t index, char *path, size_t size);

/* ---- G3 buffer layout (one contiguous pool mapped at IOVA base) ------- */
#define GTA4L_GPU_POOL_BYTES 0x40000u
#define GTA4L_GPU_POOL_RING 0x00000u
#define GTA4L_GPU_POOL_SQE 0x08000u
#define GTA4L_GPU_POOL_MEMPTRS 0x10000u
#define GTA4L_GPU_MEMPTR_RPTR 0x00u
#define GTA4L_GPU_MEMPTR_FENCE 0x40u
#define GTA4L_GPU_MEMPTR_REG 0x80u
#define GTA4L_GPU_POOL_TEST 0x11000u

#endif /* GTA4L_GPU_HW_H */
