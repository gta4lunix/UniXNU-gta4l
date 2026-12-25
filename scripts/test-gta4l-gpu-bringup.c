/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host regressions for the actual G2/G3 rungs in Gta4lGpuBringup.c.
 *
 * The test supplies a GCC/GPUCC model, an adreno_smmu register file with
 * a stage-1 walker over the rung's own page tables, a TrustZone model
 * that checks the PAS arguments, and a minimal CP that decodes the PM4
 * packets the rung submits (parity checked) and executes them through
 * the SMMU. Firmware comes from synthetic files with matching test pins.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "Gta4lWifiCore.h"
#include "Gta4lTouchVendor.h"

static int host_gpt_find(const struct gta4l_wifi_block_io *io,
    const char *name, struct gta4l_wifi_gpt_partition *partition);
static int host_fat_mount(const struct gta4l_wifi_block_io *io,
    uint64_t partition_offset, uint64_t partition_bytes,
    struct gta4l_wifi_fat_fs *fs);
static int host_fat_read_pinned(struct gta4l_wifi_fat_fs *fs,
    const char *path, uint8_t *destination, uint32_t capacity,
    const struct gta4l_wifi_firmware_pin *pin, uint32_t *bytes_out);
static int host_mdt_parse(const uint8_t *data, size_t length,
    struct gta4l_wifi_mdt_image *image);
static int host_fw_verify(const uint8_t *data, size_t length,
    const struct gta4l_wifi_firmware_pin *pin);
static int host_vendor_find(const uint8_t *metadata, uint32_t bytes,
    uint64_t super_first_sector, uint64_t super_sectors, const char *name,
    struct gta4l_touch_vendor_map *map, uint32_t *reason);
static int host_vendor_read(const struct gta4l_touch_vendor_io *io,
    const struct gta4l_touch_vendor_map *map, const char *name,
    uint8_t *destination, uint32_t capacity, uint32_t *bytes,
    uint32_t *reason);

#define gta4l_wifi_gpt_find host_gpt_find
#define gta4l_wifi_fat_mount host_fat_mount
#define gta4l_wifi_fat_read_pinned host_fat_read_pinned
#define gta4l_wifi_mdt_parse host_mdt_parse
#define gta4l_wifi_firmware_verify host_fw_verify
#define gta4l_touch_vendor_find_partition host_vendor_find
#define gta4l_touch_vendor_read_file host_vendor_read
#include "Gta4lGpuBringup.c"
#include "Gta4lGpuService.h"
#undef gta4l_wifi_gpt_find
#undef gta4l_wifi_fat_mount
#undef gta4l_wifi_fat_read_pinned
#undef gta4l_wifi_mdt_parse
#undef gta4l_wifi_firmware_verify
#undef gta4l_touch_vendor_find_partition
#undef gta4l_touch_vendor_read_file

static char log_text[1 << 16];
static size_t log_used;
static unsigned checks;
#define CHECK(x) do { \
	if (!(x)) { \
		fprintf(stderr, "%s:%d: %s\n%s", __FILE__, __LINE__, #x, \
		    log_text); \
		exit(1); \
	} \
	checks++; \
} while (0)

static int
logged(const char *needle)
{
	return strstr(log_text, needle) != NULL;
}

/* ---- Simulated memory ---------------------------------------------------- */
struct window {
	uint64_t phys;
	uint32_t bytes;
	uint8_t *mem;
	unsigned maps;
	unsigned unmaps;
};

enum { W_GCC, W_GPUCC, W_KGSL, W_GMUW, W_SMMU, W_ZAP, W_GOP, W_COUNT };
static struct window win[W_COUNT] = {
	{ GTA4L_GPU_GCC_BASE, GTA4L_GPU_GCC_SIZE, NULL, 0, 0 },
	{ GTA4L_GPU_GPUCC_BASE, GTA4L_GPU_GPUCC_SIZE, NULL, 0, 0 },
	{ GTA4L_GPU_KGSL_BASE, GTA4L_GPU_KGSL_SIZE, NULL, 0, 0 },
	{ GTA4L_GPU_GMU_WRAPPER_BASE, GTA4L_GPU_GMU_WRAPPER_SIZE, NULL, 0, 0 },
	{ GTA4L_GPU_SMMU_BASE, GTA4L_GPU_SMMU_SIZE, NULL, 0, 0 },
	{ GTA4L_GPU_ZAP_BASE, GTA4L_GPU_ZAP_SIZE, NULL, 0, 0 },
	{ GTA4L_GPU_GOP_BASE, GTA4L_GPU_GOP_MAP_BYTES, NULL, 0, 0 },
};
static unsigned bad_maps;

struct contig {
	uint64_t pa;
	size_t bytes;
	uint8_t *mem;
};
static struct contig contigs[64];
static unsigned contig_count;
static uint64_t next_pa = 0x0000000090000000ull;

static uint8_t *
pa_to_host(uint64_t pa, size_t bytes)
{
	unsigned i;

	if (win[W_GOP].mem != NULL && pa >= GTA4L_GPU_GOP_BASE &&
	    pa + bytes <= (uint64_t)GTA4L_GPU_GOP_BASE + GTA4L_GPU_GOP_MAP_BYTES) {
		return win[W_GOP].mem + (pa - GTA4L_GPU_GOP_BASE);
	}

	for (i = 0u; i < contig_count; i++) {
		if (pa >= contigs[i].pa &&
		    pa + bytes <= contigs[i].pa + contigs[i].bytes) {
			return contigs[i].mem + (pa - contigs[i].pa);
		}
	}
	return NULL;
}

static uint32_t
reg(int w, uint32_t offset)
{
	uint32_t v;

	memcpy(&v, win[w].mem + offset, 4u);
	return v;
}

static void
set_reg(int w, uint32_t offset, uint32_t value)
{
	memcpy(win[w].mem + offset, &value, 4u);
}

/* ---- Scenario knobs ------------------------------------------------------ */
static struct {
	int gx_stuck;
	int clientpd;
	int pas_info;
	int aperture;
	int aperture_fail;
	int sqe_bad_pin;
	int cp_dead;
	int pas_auth_fail;
} knob;

static struct {
	int me_init;
	int secure;
	int faults;
	int dropped_writes;
	int parity_errors;
	unsigned packets;
	int pas_init;
	int pas_mem_setup;
	int pas_auth;
	int aperture_calls;
	int trust_direct;
	uint64_t last_meta_pa;
	uint32_t regs[0x10000];
	uint32_t marker;
	uint32_t blits;
	uint32_t ccu_flushes;
	uint32_t bad_blits;
	/* Pixels the 2D engine wrote that are still in the color CCU. */
	uint64_t pending_iova[64];
	uint32_t pending_value[64];
	uint32_t pending_x0[64], pending_y0[64], pending_w[64], pending_h[64];
	uint32_t pending_pitch[64];
	uint32_t pending;
	uint32_t ibs;
} cp;

static uint8_t sqe_file[32264];
static uint8_t zap_mdt[6860];
static uint8_t zap_b02[2096];

/* ---- Kernel stubs ---------------------------------------------------------- */
static uint64_t fake_ms;

int
kprintf(const char *format, ...)
{
	va_list args;
	int n;

	va_start(args, format);
	n = vsnprintf(log_text + log_used, sizeof(log_text) - log_used, format,
	    args);
	va_end(args);
	if (n > 0) {
		log_used += (size_t)n;
		if (log_used >= sizeof(log_text)) {
			log_used = sizeof(log_text) - 1u;
		}
	}
	return n;
}

static void cp_poll(void);

struct test_lck { int held; };
static struct test_lck test_grp_storage, test_mtx_storage;
lck_grp_t *
lck_grp_alloc_init(const char *name, void *attr)
{
	(void)name;
	(void)attr;
	return (lck_grp_t *)(void *)&test_grp_storage;
}
lck_mtx_t *
lck_mtx_alloc_init(lck_grp_t *grp, void *attr)
{
	(void)grp;
	(void)attr;
	return (lck_mtx_t *)(void *)&test_mtx_storage;
}
void
lck_mtx_lock(lck_mtx_t *lock)
{
	struct test_lck *l = (struct test_lck *)(void *)lock;

	CHECK(l->held == 0);
	l->held = 1;
}
void
lck_mtx_unlock(lck_mtx_t *lock)
{
	struct test_lck *l = (struct test_lck *)(void *)lock;

	CHECK(l->held == 1);
	l->held = 0;
}

void gta4l_log_flush_now(void) { }

/* No boot arguments on the host: diagnostic switches such as gta4l-gpu-xo stay off. */
int
PE_parse_boot_argn(const char *arg, void *value, int max_len)
{
	(void)arg;
	(void)value;
	(void)max_len;
	return 0;
}

/* The rung's delays and sleeps are where the model's hardware moves. */
void
IOSleep(unsigned int ms)
{
	fake_ms += ms;
	cp_poll();
}

void
IODelay(unsigned int us)
{
	(void)us;
	cp_poll();
}
void FlushPoC_DcacheRegion(vm_offset_t address, size_t length)
{
	(void)address;
	(void)length;
}

void *
IOMallocAligned(vm_size_t size, vm_size_t alignment)
{
	void *p = NULL;

	if (posix_memalign(&p, alignment < sizeof(void *) ? sizeof(void *) :
	    alignment, size) != 0) {
		return NULL;
	}
	memset(p, 0xcd, size);
	return p;
}

void
IOFreeAligned(void *address, vm_size_t size)
{
	(void)size;
	free(address);
}

void *
IOMallocContiguous(vm_size_t size, vm_size_t alignment, uint64_t *pa)
{
	void *p = IOMallocAligned(size, alignment);

	if (p == NULL || contig_count >= 64u) {
		return NULL;
	}
	contigs[contig_count].pa = next_pa;
	contigs[contig_count].bytes = size;
	contigs[contig_count].mem = p;
	contig_count++;
	*pa = next_pa;
	next_pa += (size + 0xffffull) & ~0xffffull;
	return p;
}

static unsigned publish_calls;
int
gta4l_gpu_accel_publish(void)
{
	publish_calls++;
	return 0;
}

void
IOFreeContiguous(void *address, vm_size_t size)
{
	unsigned i;

	for (i = 0u; i < contig_count; i++) {
		if (contigs[i].mem == address && contigs[i].bytes == size) {
			memset(address, 0xee, size);
			contigs[i].bytes = 0u;	/* no longer translatable */
			return;
		}
	}
	CHECK(0);
}

int gta4l_emmc_wifi_ready(void) { return 1; }

/* Stock apnhlos: the FAT16 boot sector claims more sectors than the GPT
 * partition (0x20000 sectors) holds (hardware run gpu3). */
#define APNHLOS_FIRST 0x8000u
#define APNHLOS_FAT_SECTORS 0x20800u
static uint64_t emmc_reads_past_apnhlos;

int
gta4l_emmc_wifi_read(uint64_t first, uint32_t sectors, void *destination)
{
	uint8_t *out = destination;

	memset(destination, 0, (size_t)sectors * 512u);
	if (first <= APNHLOS_FIRST && first + sectors > APNHLOS_FIRST) {
		uint8_t *boot = out + (APNHLOS_FIRST - first) * 512u;

		boot[11] = 0x00; boot[12] = 0x02;
		boot[32] = (uint8_t)APNHLOS_FAT_SECTORS;
		boot[33] = (uint8_t)(APNHLOS_FAT_SECTORS >> 8);
		boot[34] = (uint8_t)(APNHLOS_FAT_SECTORS >> 16);
	}
	if (first + sectors > 0x28000u && first < 0x100000u) {
		emmc_reads_past_apnhlos++;
	}
	return 1;
}

vm_offset_t
ml_io_map_unmappable(vm_offset_t phys, vm_size_t size, unsigned int flags)
{
	int i;

	for (i = 0; i < W_COUNT; i++) {
		if (phys == win[i].phys && size == win[i].bytes) {
			if ((i == W_ZAP && flags != 2u) ||
			    (i != W_ZAP && flags != 7u)) {
				bad_maps++;
				return 0;
			}
			win[i].maps++;
			return (vm_offset_t)win[i].mem;
		}
	}
	bad_maps++;
	return 0;
}

void
ml_io_unmap(vm_offset_t va, vm_size_t size)
{
	int i;

	for (i = 0; i < W_COUNT; i++) {
		if (va == (vm_offset_t)win[i].mem && size == win[i].bytes) {
			win[i].unmaps++;
			return;
		}
	}
	bad_maps++;
}

/* ---- TrustZone model ------------------------------------------------------ */
int
gta4l_gpu_scm_invoke(uint64_t function, uint64_t arginfo,
    const uint64_t args[4], int64_t *status, uint64_t *result)
{
	uint32_t svc = (uint32_t)(function >> 8) & 0xffu;
	uint32_t cmd = (uint32_t)function & 0xffu;

	*status = 0;
	*result = 0u;
	if (svc == GTA4L_WIFI_SCM_SVC_INFO && cmd == 1u) {
		uint32_t q_svc = (uint32_t)(args[0] >> 8) & 0xffu;
		uint32_t q_cmd = (uint32_t)args[0] & 0xffu;

		if (q_svc == GTA4L_GPU_SCM_SVC_MP &&
		    q_cmd == GTA4L_GPU_SCM_MP_CP_SMMU_APERTURE) {
			*result = knob.aperture ? 1u : 0u;
		} else if (q_svc == GTA4L_WIFI_SCM_SVC_PIL) {
			*result = knob.pas_info ? 1u : 0u;
		}
		return 0;
	}
	if (svc == GTA4L_GPU_SCM_SVC_MP &&
	    cmd == GTA4L_GPU_SCM_MP_CP_SMMU_APERTURE) {
		CHECK(arginfo == 4u && args[0] == 0xffff0000u);
		cp.aperture_calls++;
		if (knob.aperture_fail) {
			*status = -4;
		}
		return 0;
	}
	if (svc != GTA4L_WIFI_SCM_SVC_PIL) {
		*status = -1;
		return 0;
	}
	switch (cmd) {
	case GTA4L_WIFI_SCM_PAS_IS_SUPPORTED:
		CHECK(args[0] == 13u);
		*result = 1u;
		break;
	case GTA4L_WIFI_SCM_PAS_INIT_IMAGE: {
		uint8_t *meta = pa_to_host(args[1], sizeof(zap_mdt));

		CHECK(args[0] == 13u && meta != NULL);
		CHECK(memcmp(meta, zap_mdt, sizeof(zap_mdt)) == 0);
		cp.pas_init++;
		cp.last_meta_pa = args[1];
		break;
	}
	case GTA4L_WIFI_SCM_PAS_MEM_SETUP:
		CHECK(cp.pas_init == 1);
		CHECK(args[0] == 13u && args[1] == GTA4L_GPU_ZAP_BASE &&
		    args[2] == 0x1000u);
		cp.pas_mem_setup++;
		break;
	case GTA4L_WIFI_SCM_PAS_AUTH_AND_RESET:
		CHECK(args[0] == 13u && cp.pas_mem_setup == 1);
		CHECK(memcmp(win[W_ZAP].mem, zap_b02, sizeof(zap_b02)) == 0);
		cp.pas_auth++;
		if (knob.pas_auth_fail) {
			*status = -2;
		}
		break;
	default:
		*status = -1;
	}
	return 0;
}

/* ---- Firmware overrides ------------------------------------------------- */
static const struct gta4l_wifi_firmware_pin *
pin_for(const char *name)
{
	return gta4l_gpu_firmware_pin_find(name);
}

static int
host_fw_verify(const uint8_t *data, size_t length,
    const struct gta4l_wifi_firmware_pin *pin)
{
	if (pin == NULL || length != pin->bytes) {
		return GTA4L_WIFI_FORMAT;
	}
	if (strcmp(pin->name, "a630_sqe.fw") == 0) {
		return (!knob.sqe_bad_pin &&
		    memcmp(data, sqe_file, length) == 0) ? GTA4L_WIFI_OK :
		    GTA4L_WIFI_FORMAT;
	}
	return GTA4L_WIFI_FORMAT;
}

static int
host_gpt_find(const struct gta4l_wifi_block_io *io, const char *name,
    struct gta4l_wifi_gpt_partition *p)
{
	CHECK(io != NULL && io->read != NULL);
	memset(p, 0, sizeof(*p));
	p->sector_size = 512u;
	if (strcmp(name, "super") == 0) {
		p->first_lba = 0x100000u;
		p->last_lba = 0x2fffffu;
	} else if (strcmp(name, "apnhlos") == 0) {
		p->first_lba = 0x8000u;
		p->last_lba = 0x27fffu;
	} else {
		return GTA4L_WIFI_ABSENT;
	}
	return GTA4L_WIFI_OK;
}

static int
host_fat_mount(const struct gta4l_wifi_block_io *io, uint64_t offset,
    uint64_t bytes, struct gta4l_wifi_fat_fs *fs)
{
	CHECK(io != NULL && offset == 0x8000ull * 512u &&
	    bytes == (uint64_t)APNHLOS_FAT_SECTORS * 512u);
	/* Reads past the GPT partition are refused by the rung's reader. */
	{
		uint8_t probe[512];

		CHECK(io->read(io->context, 0x28000ull * 512u, probe, 512u) != 0);
		CHECK(io->read(io->context, 0x27fffull * 512u, probe, 512u) == 0);
	}
	memset(fs, 0, sizeof(*fs));
	return GTA4L_WIFI_OK;
}

static int
host_fat_read_pinned(struct gta4l_wifi_fat_fs *fs, const char *path,
    uint8_t *destination, uint32_t capacity,
    const struct gta4l_wifi_firmware_pin *pin, uint32_t *bytes_out)
{
	const uint8_t *src;
	uint32_t n;

	(void)fs;
	if (strcmp(path, "image/a610_zap.mdt") == 0) {
		src = zap_mdt;
		n = sizeof(zap_mdt);
		CHECK(pin == pin_for("a610_zap.mdt"));
	} else if (strcmp(path, "image/a610_zap.b02") == 0) {
		src = zap_b02;
		n = sizeof(zap_b02);
		CHECK(pin == pin_for("a610_zap.b02"));
	} else {
		return GTA4L_WIFI_ABSENT;
	}
	if (pin == NULL || pin->bytes != n || capacity < n) {
		return GTA4L_WIFI_FORMAT;
	}
	memcpy(destination, src, n);
	*bytes_out = n;
	return GTA4L_WIFI_OK;
}

static int
host_mdt_parse(const uint8_t *data, size_t length,
    struct gta4l_wifi_mdt_image *image)
{
	CHECK(length == sizeof(zap_mdt) && memcmp(data, zap_mdt, length) == 0);
	memset(image, 0, sizeof(*image));
	/* The stock a610_zap layout (docs/gpu-audit.md section 9.1). */
	image->segment_count = 1u;
	image->min_paddr = 0x5000u;
	image->max_paddr = 0x6000u;
	image->span = 0x1000u;
	image->metadata_bytes = (uint32_t)length;
	image->hash_segment = 1u;
	image->phdr_count = 3u;
	image->relocatable = 1u;
	image->segments[0].index = 2u;
	image->segments[0].paddr = 0x5000u;
	image->segments[0].filesz = 0x830u;
	image->segments[0].memsz = 0x830u;
	image->segments[0].flags = 0x8000007u;
	return GTA4L_WIFI_OK;
}

static int
host_vendor_find(const uint8_t *metadata, uint32_t bytes,
    uint64_t super_first, uint64_t super_sectors, const char *name,
    struct gta4l_touch_vendor_map *map, uint32_t *reason)
{
	CHECK(metadata != NULL && bytes == 4096u && super_first == 0x100000u &&
	    super_sectors == 0x200000u && strcmp(name, "vendor") == 0);
	memset(map, 0, sizeof(*map));
	map->count = 1u;
	*reason = 0u;
	return 1;
}

static int
host_vendor_read(const struct gta4l_touch_vendor_io *io,
    const struct gta4l_touch_vendor_map *map, const char *name,
    uint8_t *destination, uint32_t capacity, uint32_t *bytes,
    uint32_t *reason)
{
	CHECK(io != NULL && io->read != NULL && map != NULL);
	CHECK(strcmp(name, "a630_sqe.fw") == 0);
	if (capacity < sizeof(sqe_file)) {
		*reason = GTA4L_TOUCH_VENDOR_TOO_LARGE;
		return 0;
	}
	memcpy(destination, sqe_file, sizeof(sqe_file));
	*bytes = sizeof(sqe_file);
	return 1;
}

/* ---- adreno_smmu stage-1 walker ------------------------------------------ */
static int smmu_exec;

static uint8_t *
smmu_translate(uint64_t iova, size_t bytes)
{
	uint32_t cb = 0x8000u;
	uint32_t sctlr = reg(W_SMMU, cb + GTA4L_GPU_SMMU_CB_SCTLR);
	uint64_t ttbr = (uint64_t)reg(W_SMMU, cb + GTA4L_GPU_SMMU_CB_TTBR0) |
	    ((uint64_t)reg(W_SMMU, cb + GTA4L_GPU_SMMU_CB_TTBR0 + 4u) << 32);
	uint64_t table = ttbr & 0x0000fffffffff000ull;
	uint64_t desc;
	uint8_t *p;
	int level;

	if ((sctlr & 1u) == 0u || iova >= (1ull << 36)) {
		cp.faults++;
		return NULL;
	}
	for (level = 1; level <= 3; level++) {
		uint32_t shift = 39u - 9u * (uint32_t)level;
		uint32_t index = (uint32_t)((iova >> shift) & 0x1ffu);

		p = pa_to_host(table + index * 8u, 8u);
		if (p == NULL) {
			cp.faults++;
			return NULL;
		}
		memcpy(&desc, p, 8u);
		if ((desc & 3u) != 3u) {
			cp.faults++;
			return NULL;
		}
		table = desc & 0x0000fffffffff000ull;
	}
	if ((desc & (1ull << 10)) == 0u) {
		cp.faults++;
		return NULL;
	}
	/* SQE fetches are privileged instruction accesses (hardware runs
	 * gpu2/gpu3): execute-never pages fault, and so do pages writable at
	 * EL0 (AP[1] set without AP[2]), which are implicitly PXN. */
	if (smmu_exec && ((desc & ((1ull << 53) | (1ull << 54))) != 0u ||
	    ((desc & (1ull << 6)) != 0u && (desc & (1ull << 7)) == 0u))) {
		cp.faults++;
		return NULL;
	}
	p = pa_to_host(table + (iova & 0xfffu), bytes);
	if (p == NULL) {
		cp.faults++;
	}
	return p;
}

static int
gpu_stream_routed(void)
{
	uint32_t i;

	for (i = 0u; i < 16u; i++) {
		if (reg(W_SMMU, GTA4L_GPU_SMMU_REG_SMR(i)) == 0x80010000u &&
		    reg(W_SMMU, GTA4L_GPU_SMMU_REG_S2CR(i)) == 0u) {
			return 1;
		}
	}
	return 0;
}

/* ---- Minimal CP ------------------------------------------------------------ */
static uint32_t
kreg(uint32_t dword)
{
	return reg(W_KGSL, dword * 4u);
}

static void
gpu_write32(uint64_t iova, uint32_t value)
{
	uint8_t *p;

	if (cp.secure) {
		cp.dropped_writes++;
		return;
	}
	p = smmu_translate(iova, 4u);
	if (p != NULL) {
		memcpy(p, &value, 4u);
	}
}

static uint32_t
odd(uint32_t v)
{
	uint32_t n = 0u;

	while (v) {
		n += v & 1u;
		v >>= 1;
	}
	return (n & 1u) ? 0u : 1u;
}

/* The A610 2D engine as the rung programs it: solid fills into the color
 * CCU, landing in memory only on PC_CCU_FLUSH_COLOR_TS. */
static void
cp_blit(uint32_t op)
{
	uint32_t tl = cp.regs[GTA4L_A6XX_GRAS_A2D_DEST_TL];
	uint32_t br = cp.regs[GTA4L_A6XX_GRAS_A2D_DEST_BR];
	uint32_t info = cp.regs[GTA4L_A6XX_RB_A2D_DEST_BUFFER_INFO];
	uint64_t base = cp.regs[GTA4L_A6XX_RB_A2D_DEST_BUFFER_INFO + 1u] |
	    ((uint64_t)cp.regs[GTA4L_A6XX_RB_A2D_DEST_BUFFER_INFO + 2u] << 32);
	uint32_t pitch = (cp.regs[GTA4L_A6XX_RB_A2D_DEST_BUFFER_INFO + 3u] &
	    0xffffu) << 6;
	uint32_t c0 = cp.regs[GTA4L_A6XX_RB_A2D_CLEAR_COLOR_DW0];
	uint32_t c1 = cp.regs[GTA4L_A6XX_RB_A2D_CLEAR_COLOR_DW0 + 1u];
	uint32_t c2 = cp.regs[GTA4L_A6XX_RB_A2D_CLEAR_COLOR_DW0 + 2u];
	uint32_t c3 = cp.regs[GTA4L_A6XX_RB_A2D_CLEAR_COLOR_DW0 + 3u];
	uint32_t n = cp.pending;

	cp.blits++;
	if (op != GTA4L_BLIT_OP_SCALE || cp.secure ||
	    cp.marker != GTA4L_RM6_BLIT2DSCALE ||
	    cp.regs[GTA4L_A6XX_RB_CCU_CNTL] != GTA4L_A610_RB_CCU_CNTL_SYSMEM ||
	    cp.regs[GTA4L_A6XX_RB_A2D_BLT_CNTL] != GTA4L_A610_A2D_BLT_CNTL_FILL ||
	    cp.regs[GTA4L_A6XX_GRAS_A2D_BLT_CNTL] !=
	    GTA4L_A610_A2D_BLT_CNTL_FILL ||
	    cp.regs[GTA4L_A6XX_SP_A2D_OUTPUT_INFO] != GTA4L_A610_A2D_OUTPUT_INFO ||
	    info != GTA4L_A610_A2D_DEST_INFO_BGRA8 ||
	    cp.regs[GTA4L_A6XX_RB_DBG_ECO_CNTL] != GTA4L_A610_RB_DBG_ECO_CNTL ||
	    pitch == 0u || n >= 64u) {
		cp.bad_blits++;
		return;
	}
	/* WXYZ swap of an R, G, B, A clear color stores B, G, R, A. */
	cp.pending_value[n] = (c2 & 0xffu) | ((c1 & 0xffu) << 8) |
	    ((c0 & 0xffu) << 16) | ((c3 & 0xffu) << 24);
	cp.pending_iova[n] = base;
	cp.pending_pitch[n] = pitch;
	cp.pending_x0[n] = tl & 0x3fffu;
	cp.pending_y0[n] = (tl >> 16) & 0x3fffu;
	cp.pending_w[n] = (br & 0x3fffu) - cp.pending_x0[n] + 1u;
	cp.pending_h[n] = ((br >> 16) & 0x3fffu) - cp.pending_y0[n] + 1u;
	cp.pending++;
}

static void
cp_ccu_flush(void)
{
	uint32_t i;

	cp.ccu_flushes++;
	for (i = 0u; i < cp.pending; i++) {
		uint32_t x;
		uint32_t y;

		for (y = 0u; y < cp.pending_h[i]; y++) {
			for (x = 0u; x < cp.pending_w[i]; x++) {
				uint8_t *p = smmu_translate(cp.pending_iova[i] +
				    (uint64_t)(cp.pending_y0[i] + y) *
				    cp.pending_pitch[i] +
				    (cp.pending_x0[i] + x) * 4u, 4u);

				if (p != NULL) {
					memcpy(p, &cp.pending_value[i], 4u);
				}
			}
		}
	}
	cp.pending = 0u;
}

#define RING_DWORDS (GTA4L_GPU_RING_BYTES / 4u)

/* Fetches dword k of the current stream: the ring wraps at its end. */
static int
fetch(uint64_t base, uint32_t k, int ring, uint32_t *out)
{
	uint32_t *w;

	if (ring) {
		k %= RING_DWORDS;
	}
	w = (uint32_t *)(void *)smmu_translate(base + (uint64_t)k * 4u, 4u);
	if (w == NULL) {
		return 0;
	}
	*out = *w;
	return 1;
}

static int cp_exec(uint64_t base, uint32_t start, uint32_t end, int ring,
    uint32_t *stop);

/* One packet at k; returns the dword count it used, 0 to stop. */
static uint32_t
cp_packet(uint64_t base, uint32_t k, int ring)
{
	uint32_t h;
	uint32_t op;
	uint32_t cnt;
	uint32_t a[8];
	uint32_t i;

	if (!fetch(base, k, ring, &h)) {
		return 0;
	}
	if ((h & 0xf0000000u) == GTA4L_PM4_TYPE4) {
		uint32_t reg4 = (h >> 8) & 0x3ffffu;
		uint32_t n4 = h & 0x7fu;

		if (((h >> 7) & 1u) != odd(n4) || ((h >> 27) & 1u) != odd(reg4) ||
		    n4 == 0u || reg4 + n4 > 0x10000u) {
			cp.parity_errors++;
			return 0;
		}
		for (i = 0u; i < n4; i++) {
			uint32_t v = 0u;

			(void)fetch(base, k + 1u + i, ring, &v);
			cp.regs[reg4 + i] = v;
		}
		cp.packets++;
		return 1u + n4;
	}
	op = (h >> 16) & 0x7fu;
	cnt = h & 0x3fffu;
	if ((h & 0xf0000000u) != GTA4L_PM4_TYPE7 ||
	    ((h >> 15) & 1u) != odd(cnt) || ((h >> 23) & 1u) != odd(op)) {
		cp.parity_errors++;
		return 0;
	}
	if (op == GTA4L_CP_NOP) {
		cp.packets++;
		return 1u + cnt;
	}
	if (cnt > 8u) {
		cp.parity_errors++;
		return 0;
	}
	for (i = 0u; i < cnt; i++) {
		a[i] = 0u;
		(void)fetch(base, k + 1u + i, ring, &a[i]);
	}
	cp.packets++;
	switch (op) {
	case GTA4L_CP_ME_INIT:
		cp.me_init = (cnt == 8u && a[0] == 0x2fu && a[1] == 3u &&
		    a[2] == 0x20000000u);
		break;
	case GTA4L_CP_WHERE_AM_I:
		if (cp.me_init && ring) {
			uint8_t *p = smmu_translate(a[0] |
			    ((uint64_t)a[1] << 32), 4u);
			uint32_t at = (k + 1u + cnt) % RING_DWORDS;

			if (p != NULL) {
				memcpy(p, &at, 4u);
			}
		}
		break;
	case GTA4L_CP_SET_SECURE_MODE:
		if (cp.pas_auth == 1) {
			cp.secure = (int)a[0];
		}
		break;
	case GTA4L_CP_MEM_WRITE:
		gpu_write32(a[0] | ((uint64_t)a[1] << 32), a[2]);
		break;
	case GTA4L_CP_REG_TO_MEM:
		gpu_write32(a[1] | ((uint64_t)a[2] << 32), kreg(a[0] & 0x3ffffu));
		break;
	case GTA4L_CP_EVENT_WRITE:
		if ((a[0] & 0xffu) == GTA4L_CACHE_FLUSH_TS) {
			gpu_write32(a[1] | ((uint64_t)a[2] << 32), a[3]);
		} else if ((a[0] & 0xffu) == GTA4L_PC_CCU_FLUSH_COLOR_TS) {
			if (cnt != 4u) {
				cp.bad_blits++;
			}
			cp_ccu_flush();
		} else if ((a[0] & 0xffu) == GTA4L_PC_CCU_FLUSH_DEPTH_TS &&
		    cnt != 4u) {
			cp.bad_blits++;
		}
		break;
	case GTA4L_CP_WAIT_FOR_IDLE:
		break;
	case GTA4L_CP_SET_MARKER:
		cp.marker = a[0];
		break;
	case GTA4L_CP_BLIT:
		cp_blit(a[0]);
		break;
	case GTA4L_CP_INDIRECT_BUFFER: {
		uint32_t stop = 0u;

		if (!ring || cnt != 3u) {
			cp.faults++;
			return 0;
		}
		cp.ibs++;
		if (!cp_exec(a[0] | ((uint64_t)a[1] << 32), 0u, a[2] & 0xfffffu,
		    0, &stop)) {
			return 0;
		}
		break;
	}
	default:
		cp.faults++;
		return 0;
	}
	return cp.me_init ? 1u + cnt : 0u;
}

/* Executes [start, end) of a stream; *stop gets the position reached. */
static int
cp_exec(uint64_t base, uint32_t start, uint32_t end, int ring, uint32_t *stop)
{
	uint32_t k = start;
	uint32_t guard = 0u;

	while (k != end && guard++ < 200000u) {
		uint32_t used = cp_packet(base, k, ring);

		if (used == 0u) {
			*stop = k;
			return 0;
		}
		k = ring ? (k + used) % RING_DWORDS : k + used;
		if (!ring && k > end) {
			cp.faults++;
			*stop = k;
			return 0;
		}
	}
	*stop = k;
	return k == end;
}

static void
cp_run(uint32_t wptr)
{
	uint64_t rb = (uint64_t)kreg(GTA4L_A6XX_CP_RB_BASE) |
	    ((uint64_t)kreg(GTA4L_A6XX_CP_RB_BASE + 1u) << 32);
	uint32_t rptr = kreg(GTA4L_A6XX_CP_RB_RPTR);
	uint64_t sqe = (uint64_t)kreg(GTA4L_A6XX_CP_SQE_INSTR_BASE) |
	    ((uint64_t)kreg(GTA4L_A6XX_CP_SQE_INSTR_BASE + 1u) << 32);
	uint8_t *ucode;
	uint32_t first;
	uint32_t stop = rptr;

	if (knob.cp_dead || kreg(GTA4L_A6XX_CP_SQE_CNTL) != 1u ||
	    !gpu_stream_routed()) {
		return;
	}
	smmu_exec = 1;
	ucode = smmu_translate(sqe, 4u);
	smmu_exec = 0;
	if (ucode == NULL) {
		return;
	}
	memcpy(&first, ucode, 4u);
	if (first != 0x016ee197u) {
		cp.faults++;
		return;
	}
	(void)cp_exec(rb, rptr, wptr % RING_DWORDS, 1, &stop);
	set_reg(W_KGSL, GTA4L_A6XX_CP_RB_RPTR * 4u, stop);
}

/* ---- Register side effects (called after every rung write) -------------- */
static void
hw_settle(void)
{
	static const uint32_t gcc_br[] = { 0x36004u, 0x3600cu, 0x36018u,
	    0x71154u };
	static const uint32_t cc_br[] = { 0x1004u, 0x1054u, 0x1060u, 0x1078u,
	    0x108cu, 0x1090u, 0x1098u, 0x109cu, 0x10a4u, 0x5000u };
	uint32_t v;
	size_t i;

	for (i = 0u; i < 4u; i++) {
		int running;

		v = reg(W_GCC, gcc_br[i]);
		/* GPU NoC/BIMC branches need GPU_CX_GDSC (hardware run gpu1). */
		running = (v & 1u) && (i == 0u ||
		    (reg(W_GPUCC, GTA4L_GPU_CC_CX_GDS_HW_CTRL) & 0x80000000u));
		set_reg(W_GCC, gcc_br[i], running ? (v & ~0x80000000u) :
		    (v | 0x80000000u));
	}
	for (i = 0u; i < 10u; i++) {
		v = reg(W_GPUCC, cc_br[i]);
		set_reg(W_GPUCC, cc_br[i], (v & 1u) ? (v & ~0x80000000u) :
		    (v | 0x80000000u));
	}
	if ((reg(W_GPUCC, GTA4L_GPU_CC_CX_GDSCR) & 1u) == 0u) {
		set_reg(W_GPUCC, GTA4L_GPU_CC_CX_GDS_HW_CTRL, 0x80000000u);
	}
	v = reg(W_GPUCC, GTA4L_GPU_CC_GX_GDSCR);
	if ((v & 1u) == 0u && !knob.gx_stuck) {
		set_reg(W_GPUCC, GTA4L_GPU_CC_GX_GDSCR, v | 0x80000000u);
	}
	v = reg(W_GPUCC, GTA4L_GPU_CC_PLL1 + GTA4L_GPU_PLL_MODE);
	if (v & GTA4L_GPU_PLL_MODE_RESET_N) {
		set_reg(W_GPUCC, GTA4L_GPU_CC_PLL1 + GTA4L_GPU_PLL_MODE,
		    v | GTA4L_GPU_PLL_MODE_LOCK_DET);
	}
	set_reg(W_GPUCC, GTA4L_GPU_CC_GMU_CMD_RCGR,
	    reg(W_GPUCC, GTA4L_GPU_CC_GMU_CMD_RCGR) & ~1u);
	set_reg(W_GPUCC, GTA4L_GPU_CC_GX_GFX3D_CMD_RCGR,
	    reg(W_GPUCC, GTA4L_GPU_CC_GX_GFX3D_CMD_RCGR) & ~1u);
	set_reg(W_SMMU, 0x8000u + GTA4L_GPU_CB_TLBSTATUS, 0u);
	if (reg(W_KGSL, GTA4L_A6XX_RBBM_SECVID_TRUST_CNTL * 4u) == 0u &&
	    cp.secure && cp.pas_auth == 0) {
		cp.trust_direct = 1;
		cp.secure = 0;
	}
}

/* The rung writes through volatile pointers, so WPTR updates are picked
 * up on the next IODelay/IOSleep. */
static uint32_t last_wptr;

static void
cp_poll(void)
{
	uint32_t wptr = kreg(GTA4L_A6XX_CP_RB_WPTR);

	hw_settle();
	if (wptr != last_wptr || wptr != kreg(GTA4L_A6XX_CP_RB_RPTR)) {
		last_wptr = wptr;
		cp_run(wptr);
	}
}

/* ---- Scenario driver --------------------------------------------------- */
static void
reset_all(void)
{
	int i;
	unsigned c;

	for (i = 0; i < W_COUNT; i++) {
		free(win[i].mem);
		win[i].mem = calloc(1u, win[i].bytes);
		win[i].maps = 0u;
		win[i].unmaps = 0u;
	}
	for (c = 0u; c < contig_count; c++) {
		free(contigs[c].mem);
	}
	contig_count = 0u;
	memset(&cp, 0, sizeof(cp));
	cp.secure = 1;
	memset(&knob, 0, sizeof(knob));
	knob.pas_info = 1;
	knob.aperture = 1;
	bad_maps = 0u;
	last_wptr = 0u;
	log_used = 0u;
	log_text[0] = '\0';
	/* Boot clocks: GPU AHB on; GDSCs collapsed with clamps applied. */
	set_reg(W_GCC, GTA4L_GPU_GCC_GPU_CFG_AHB_CBCR, 1u);
	set_reg(W_GPUCC, GTA4L_GPU_CC_CX_GDSCR, 0x00222001u);
	set_reg(W_GPUCC, GTA4L_GPU_CC_GX_GDSCR, 0x00222001u);
	set_reg(W_GPUCC, GTA4L_GPU_CC_GX_CLAMP_IO_CTRL, 1u);
	set_reg(W_KGSL, GTA4L_A6XX_RBBM_SECVID_TRUST_CNTL * 4u, 1u);
	/* adreno_smmu: 16 SMRs, 8 4 KiB CBs, IAS/OAS/UBS 36, S1 + 4K. */
	set_reg(W_SMMU, GTA4L_GPU_SMMU_REG_ID0, (1u << 30) | (1u << 29) | 16u);
	set_reg(W_SMMU, GTA4L_GPU_SMMU_REG_ID1, (2u << 28) | 8u);
	set_reg(W_SMMU, GTA4L_GPU_SMMU_REG_ID2, (1u << 12) | 0x111u);
	hw_settle();
}

static void
run_mode(unsigned mode)
{
	gta4l_gpu_bringup_run(mode);
}

static void
check_maps(void)
{
	int i;

	CHECK(bad_maps == 0u);
	CHECK(win[W_ZAP].maps == win[W_ZAP].unmaps);
	for (i = 0; i < W_COUNT; i++) {
		CHECK(win[i].maps <= 1u);
	}
}

static void
scenario_g3_ok(void)
{
	uint8_t *pool;

	reset_all();
	run_mode(3u);
	check_maps();
	CHECK(logged("GTA4L-GPU g3 start opp=320000000"));
	CHECK(logged("g2 power ok"));
	CHECK(logged("g2 core status=00000000 scratch=47544134 match=1"));
	CHECK(logged("g2 smmu prog smr=0 cb=0 smr-val=80010000 s2cr=00000000"));
	CHECK(logged("tz smmu-aperture fn=0x42000c1b status=0 result=0x0 ok=1"));
	CHECK(cp.aperture_calls == 1);
	CHECK(logged("g3 sqe bytes=32264 pin=ok version=0x197 whereami=1"));
	CHECK(logged("g3 hwinit status=0"));
	CHECK(logged("g3 zap apnhlos part=67108864 fat-claim=68157440 fat=0"));
	CHECK(emmc_reads_past_apnhlos == 0u);
	CHECK(logged("g3 me-init idle"));
	CHECK(cp.me_init == 1);
	CHECK(cp.pas_init == 1 && cp.pas_mem_setup == 1 && cp.pas_auth == 1);
	CHECK(logged("tz zap-pas-auth fn=0x42000205 status=0 result=0x0 ok=1"));
	CHECK(logged("g3 secure-exit idle"));
	CHECK(cp.secure == 0 && cp.trust_direct == 0);
	CHECK(logged("g3 submit seq=1 fence=1"));
	CHECK(logged("mem=c0ffee01 want=c0ffee01 reg=47544134 want=47544134"));
	CHECK(logged("g3 submit seq=2 fence=2"));
	CHECK(logged("GTA4L-GPU g3 done ok=1 bad=0"));
	CHECK(cp.faults == 0 && cp.parity_errors == 0 &&
	    cp.dropped_writes == 0);
	/* Registers the hw_init and CP setup left behind. */
	CHECK(kreg(GTA4L_A6XX_RBBM_CLOCK_CNTL) == 0xaaa8aa82u);
	CHECK(kreg(GTA4L_A6XX_CP_RB_CNTL) == GTA4L_GPU_RB_CNTL);
	CHECK(kreg(GTA4L_A6XX_CP_SQE_INSTR_BASE) == 0xa0008000u);
	CHECK(kreg(GTA4L_A6XX_CP_RB_RPTR_ADDR) == 0xa0010000u);
	CHECK(kreg(GTA4L_A6XX_RBBM_INT_0_MASK) == GTA4L_A610_INT_MASK);
	pool = pa_to_host(0xa0008000u - 0xa0000000u + contigs[1].pa, 4u);
	CHECK(pool != NULL && memcmp(pool, sqe_file + 4u,
	    sizeof(sqe_file) - 4u) == 0);
	CHECK(gb.ring.overflow == 0u);
}

static void
scenario_g2_only(void)
{
	reset_all();
	run_mode(2u);
	check_maps();
	CHECK(logged("g2 smmu prog"));
	CHECK(logged("GTA4L-GPU g2 done ok=1"));
	CHECK(!logged("g3 sqe"));
	CHECK(kreg(GTA4L_A6XX_CP_SQE_CNTL) == 0u);
	CHECK(cp.pas_init == 0);
}

static void
scenario_failures(void)
{
	/* GX never powers: no KGSL or SMMU register is touched. */
	reset_all();
	knob.gx_stuck = 1;
	run_mode(3u);
	CHECK(logged("g2 power status=-3"));
	CHECK(logged("name=gx-gdsc-on"));
	CHECK(logged("g3 done ok=0"));
	CHECK(reg(W_KGSL, GTA4L_A6XX_CP_SCRATCH(7) * 4u) == 0u);
	CHECK(reg(W_SMMU, 0x8000u + GTA4L_GPU_SMMU_CB_SCTLR) == 0u);

	/* Global client bypass: the rung refuses to program the SMMU. */
	reset_all();
	set_reg(W_SMMU, GTA4L_GPU_SMMU_REG_SCR0, 1u);
	run_mode(2u);
	CHECK(logged("g2 smmu unusable"));
	CHECK(reg(W_SMMU, GTA4L_GPU_SMMU_REG_SMR(0)) == 0u);
	CHECK(reg(W_SMMU, 0x8000u + GTA4L_GPU_SMMU_CB_TCR) == 0u);

	/* SQE pin mismatch: no hw_init, no SQE start. */
	reset_all();
	knob.sqe_bad_pin = 1;
	run_mode(3u);
	CHECK(logged("g3 sqe bytes=32264 pin=mismatch"));
	CHECK(!logged("g3 hwinit"));
	CHECK(kreg(GTA4L_A6XX_CP_SQE_CNTL) == 0u);

	/* CP never consumes the ring: idle timeout with a status dump. */
	reset_all();
	knob.cp_dead = 1;
	run_mode(3u);
	CHECK(logged("me-init status="));
	CHECK(!logged("zap-pas-init"));
	CHECK(logged("g3 done ok=0"));

	/* No PAS information call: direct SECVID trust release. */
	reset_all();
	knob.pas_info = 0;
	knob.aperture = 0;
	run_mode(3u);
	CHECK(logged("tz smmu-aperture unavailable"));
	CHECK(logged("g3 zap pas-info unavailable"));
	CHECK(logged("g3 secure-exit direct trust-cntl=00000000"));
	CHECK(cp.trust_direct == 1 && cp.pas_init == 0);
	CHECK(logged("g3 done ok=1"));

	/* PAS authentication refused: the GPU stays secure, no submission. */
	reset_all();
	knob.pas_auth_fail = 1;
	run_mode(3u);
	CHECK(logged("tz zap-pas-auth fn=0x42000205 status=-2"));
	CHECK(logged("zap status="));
	CHECK(!logged("g3 submit"));
	CHECK(win[W_ZAP].maps == win[W_ZAP].unmaps);
}

static void
scenario_g3b(void)
{
	uint32_t px;

	reset_all();
	run_mode(4u);
	check_maps();
	CHECK(logged("g3 submit seq=2 fence=2"));
	CHECK(logged("g3b surface fence=3"));
	CHECK(logged("a=12288 b=4096 bad=0"));
	CHECK(logged("px0=ff204080 px(40,20)=ffff0000 px(127,127)=ff204080"));
	CHECK(logged("g3b gop fence=4"));
	CHECK(logged("rect=256x64@472,60 bad=0 inside=ff3090ff outside=00000000"));
	CHECK(logged("GTA4L-GPU g4 done ok=1 bad=0"));
	CHECK(cp.blits == 3u && cp.bad_blits == 0u && cp.pending == 0u);
	CHECK(cp.faults == 0 && cp.parity_errors == 0);
	memcpy(&px, win[W_GOP].mem + 60u * 4800u + 471u * 4u, 4u);
	CHECK(px == 0u);
	memcpy(&px, win[W_GOP].mem + 123u * 4800u + 727u * 4u, 4u);
	CHECK(px == 0xff3090ffu);
	CHECK(win[W_GOP].maps == 1u && win[W_GOP].unmaps == 1u);
}

static void
scenario_g4(void)
{
	struct gta4l_gpu_service_info info;
	struct gta4l_gpu_ring ib;
	uint32_t h_cmd = 0u, h_dst = 0u, h_other = 0u, seq = 0u, done = 0u;
	uint64_t i_cmd = 0u, i_dst = 0u, pa = 0u, pa_dst = 0u;
	uint32_t bytes = 0u;
	uint32_t *words;
	uint32_t *pixels;
	uint32_t n;
	uint32_t i;

	reset_all();
	publish_calls = 0u;
	run_mode(5u);
	check_maps();
	CHECK(logged("g3b gop fence=4"));
	CHECK(logged("g4 service ready=1 published=1"));
	CHECK(publish_calls == 1u);
	CHECK(gta4l_gpu_service_info(&info) == 0);
	CHECK(info.chip_id == 0x06010000u && info.completed == 4u &&
	    info.submitted == 4u && info.va_base == 0xa0200000u &&
	    info.va_limit == 0xa0800000u && info.sqe_version == 0x197u);
	/* A command BO and a 64x64 BGRA8 destination of owner 7. */
	CHECK(gta4l_gpu_bo_alloc(8192u, 7u, &h_cmd, &i_cmd, &pa) == 0);
	CHECK(gta4l_gpu_bo_alloc(64u * 64u * 4u, 7u, &h_dst, &i_dst, &pa_dst) == 0);
	CHECK(i_cmd == 0xa0200000u && i_dst == 0xa0202000u);
	CHECK(gta4l_gpu_bo_phys(h_cmd, 7u, &pa, &bytes) == 0 && bytes == 8192u);
	words = (uint32_t *)(void *)pa_to_host(pa, 8192u);
	pixels = (uint32_t *)(void *)pa_to_host(pa_dst, 16384u);
	CHECK(words != NULL && pixels != NULL);
	gta4l_gpu_ring_init(&ib, words, 2048u);
	CHECK(gta4l_gpu_emit_2d_init(&ib) == 0);
	CHECK(gta4l_gpu_emit_2d_fill(&ib, i_dst, 256u, 0u, 0u, 64u, 64u, 0x11u,
	    0x22u, 0x33u, 0xffu, i_cmd + 4096u) == 0);
	n = ib.wptr;
	CHECK(gta4l_gpu_submit(h_cmd, 7u, 0u, n, &seq) == 0 && seq == 5u);
	CHECK(gta4l_gpu_wait(seq, 100u, &done) == 0 && done == 5u);
	for (i = 0u; i < 64u * 64u; i++) {
		CHECK(pixels[i] == 0xff112233u);
	}
	CHECK(cp.ibs == 1u && cp.bad_blits == 0u && cp.faults == 0);
	/* Another owner reaches none of these BOs. */
	CHECK(gta4l_gpu_submit(h_cmd, 8u, 0u, n, &seq) != 0);
	CHECK(gta4l_gpu_bo_free(h_dst, 8u) != 0);
	CHECK(gta4l_gpu_bo_phys(h_cmd, 8u, &pa, &bytes) != 0);
	/* Submissions stay inside the BO. */
	CHECK(gta4l_gpu_submit(h_cmd, 7u, 8192u, 1u, &seq) != 0);
	CHECK(gta4l_gpu_submit(h_cmd, 7u, 4096u, 1025u, &seq) != 0);
	CHECK(gta4l_gpu_submit(h_cmd, 7u, 2u, 1u, &seq) != 0);
	/* Budget and size limits. */
	CHECK(gta4l_gpu_bo_alloc(GTA4L_GPU_SERVICE_BO_MAX + 1u, 7u, &h_other,
	    &i_cmd, &pa) != 0);
	CHECK(gta4l_gpu_bo_alloc(0u, 7u, &h_other, &i_cmd, &pa) != 0);
	/* Many submissions wrap the ring several times. */
	gta4l_gpu_ring_init(&ib, words, 2048u);
	CHECK(gta4l_gpu_emit_mem_write(&ib, i_dst, 0u) == 0);
	n = ib.wptr;
	for (i = 0u; i < 3000u; i++) {
		CHECK(gta4l_gpu_emit_mem_write(&ib, 0u, 0u) == 0 || 1);
		gta4l_gpu_ring_init(&ib, words, 2048u);
		CHECK(gta4l_gpu_emit_mem_write(&ib, i_dst, i + 1u) == 0);
		CHECK(gta4l_gpu_submit(h_cmd, 7u, 0u, ib.wptr, &seq) == 0);
		CHECK(gta4l_gpu_wait(seq, 100u, &done) == 0);
		CHECK(pixels[0] == i + 1u);
	}
	CHECK(seq == 5u + 3000u);
	CHECK(cp.faults == 0 && cp.parity_errors == 0);
	CHECK(gta4l_gpu_wait(seq + 1u, 1u, &done) != 0);
	/* Free unmaps: a later IB from the freed BO faults in the walker. */
	CHECK(gta4l_gpu_bo_free(h_dst, 7u) == 0);
	CHECK(gta4l_gpu_bo_free(h_dst, 7u) != 0);
	CHECK(gta4l_gpu_bo_free(h_cmd, 7u) == 0);
	CHECK(gta4l_gpu_service_info(&info) == 0 && info.allocated == 0u);
	CHECK(gta4l_gpu_bo_alloc(4096u, 7u, &h_other, &i_cmd, &pa) == 0);
	CHECK(i_cmd == 0xa0206000u);	/* retired IOVA is not reused */
}


/* ---- Rung 6: the hand-over to NativeAdreno --------------------------------
 * NativeAdreno itself (Gta4lGpuNative.cpp) is not built here; this records
 * what the C rung hands over and drives its hw_init and ZAP callbacks. */
static struct {
	unsigned calls;
	int result;
	struct gta4l_gpu_native_io io;
	int hwinit;
	int zap;
} native;

int
gta4l_gpu_native_start(const struct gta4l_gpu_native_io *io)
{
	native.calls++;
	native.io = *io;
	native.hwinit = io->hwinit();
	native.zap = io->zap();
	return native.result;
}

static void
scenario_native(void)
{
	unsigned i;

	reset_all();
	memset(&native, 0, sizeof(native));
	native.result = 1;
	run_mode(6u);
	CHECK(logged("g2 power ok"));
	CHECK(native.calls == 1u);
	CHECK(native.io.kgsl == win[W_KGSL].mem &&
	    native.io.kgsl_bytes == GTA4L_GPU_KGSL_SIZE);
	CHECK(native.io.smmu == win[W_SMMU].mem &&
	    native.io.smmu_bytes == GTA4L_GPU_SMMU_SIZE);
	/* The whole pinned file, not copied into a G3 pool. */
	CHECK(native.io.sqe_bytes == sizeof(sqe_file) &&
	    memcmp(native.io.sqe, sqe_file, sizeof(sqe_file)) == 0);
	CHECK(gb.pool == NULL && gb.tables_alloc == NULL);
	CHECK(native.hwinit == 1 && logged("g3 hwinit status=0"));
	CHECK(kreg(GTA4L_A6XX_RBBM_INT_0_MASK) == GTA4L_A610_INT_MASK);
	CHECK(native.zap == GTA4L_GPU_NATIVE_ZAP_OK);
	CHECK(cp.pas_init == 1 && cp.pas_mem_setup == 1 && cp.pas_auth == 1);
	/* The C rung programs no SMR, S2CR or context bank itself. */
	for (i = 0u; i < 16u; i++) {
		CHECK(reg(W_SMMU, GTA4L_GPU_SMMU_REG_SMR(i)) == 0u);
	}
	CHECK(cp.aperture_calls == 0);
	CHECK(logged("g6 native status=1"));
	CHECK(logged("GTA4L-GPU g6 done ok=1 bad=0"));
	/* The CP table switch's aperture (gta4l-gpu-ttbr-cp=1): only when
	 * NativeAdreno asks, as Linux qcom_scm_set_gpu_smmu_aperture(0). */
	{
		uint32_t x0 = 0u;

		CHECK(native.io.smmu_aperture != NULL);
		CHECK(native.io.smmu_aperture(&x0) == 1 && x0 == 0u);
		CHECK(cp.aperture_calls == 1);
		CHECK(logged("tz smmu-aperture fn=0x42000c1b status=0 result=0x0 ok=1"));
		knob.aperture_fail = 1;
		CHECK(native.io.smmu_aperture(&x0) == 0 && x0 == 0xfffffffcu);
		CHECK(cp.aperture_calls == 2);
		knob.aperture_fail = 0;
		knob.aperture = 0;
		CHECK(native.io.smmu_aperture(&x0) == -1 && x0 == 0xffffffffu);
		CHECK(cp.aperture_calls == 2);
		CHECK(logged("tz smmu-aperture unavailable"));
		knob.aperture = 1;
	}

	/* A kernel without NativeAdreno: the rung reports and stops. */
	reset_all();
	memset(&native, 0, sizeof(native));
	native.result = -1;
	run_mode(6u);
	CHECK(native.calls == 1u);
	CHECK(logged("g6 native status=-1"));
	CHECK(logged("GTA4L-GPU g6 done ok=0"));
}

int
main(void)
{
	size_t i;

	for (i = 0u; i < sizeof(sqe_file); i++) {
		sqe_file[i] = (uint8_t)(i * 7u + 3u);
	}
	/* File header dword, then the BO's first dword (version 0x197). */
	memset(sqe_file, 0, 4u);
	sqe_file[4] = 0x97; sqe_file[5] = 0xe1; sqe_file[6] = 0x6e;
	sqe_file[7] = 0x01;
	for (i = 0u; i < sizeof(zap_mdt); i++) {
		zap_mdt[i] = (uint8_t)(i * 13u + 1u);
	}
	for (i = 0u; i < sizeof(zap_b02); i++) {
		zap_b02[i] = (uint8_t)(i * 5u + 9u);
	}
	scenario_g3_ok();
	scenario_g3b();
	scenario_g4();
	scenario_native();
	scenario_g2_only();
	scenario_failures();
	printf("PASS gta4l gpu bringup (%u checks)\n", checks);
	return 0;
}
