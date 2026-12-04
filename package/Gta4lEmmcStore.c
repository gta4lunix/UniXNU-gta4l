// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Portable gta4l Data-store layout and authorization policy. See the header
// for the contract; this file performs no I/O and knows no controller
// register.

#include <stddef.h>
#include <string.h>

#include "Gta4lEmmcStore.h"

static int
gta4l_emmc_store_add(uint64_t a, uint64_t b, uint64_t *out)
{
	if (a > (UINT64_MAX - b)) {
		return 1;
	}
	*out = a + b;
	return 0;
}

static int
gta4l_emmc_store_mul(uint64_t a, uint64_t b, uint64_t *out)
{
	if ((a != 0u) && (b > (UINT64_MAX / a))) {
		return 1;
	}
	*out = a * b;
	return 0;
}

static int
gta4l_emmc_store_fail(uint32_t *reason, uint32_t value)
{
	if (reason != 0) {
		*reason = value;
	}
	return 0;
}

int
gta4l_emmc_store_plan_build(const struct gta4l_emmc_store_geometry *geometry,
    struct gta4l_emmc_store_plan *plan, uint32_t *reason)
{
	uint64_t sectors;
	uint64_t usable;
	uint64_t pages;
	uint64_t record_area;
	uint64_t record_bytes;
	uint64_t record_blocks;
	uint64_t blocks;
	uint64_t root_blocks;
	uint64_t needed;
	uint64_t first_block;
	uint64_t first_lba;
	uint64_t last_lba;
	uint64_t block_sectors;

	if (reason != 0) {
		*reason = GTA4L_EMMC_STORE_OK;
	}
	if ((geometry == 0) || (plan == 0)) {
		return gta4l_emmc_store_fail(reason,
		    GTA4L_EMMC_STORE_BAD_ARGUMENT);
	}
	memset(plan, 0, sizeof(*plan));
	if ((geometry->partition_first_lba >= geometry->partition_last_lba) ||
	    (geometry->root_image_bytes == 0u) ||
	    (geometry->disk_bytes == 0u) ||
	    (geometry->guard_blocks == 0u)) {
		return gta4l_emmc_store_fail(reason,
		    GTA4L_EMMC_STORE_GEOMETRY);
	}
	if (((geometry->partition_first_lba %
	    GTA4L_EMMC_STORE_SECTORS_PER_BLOCK) != 0u) ||
	    ((geometry->root_image_bytes %
	    GTA4L_EMMC_STORE_BLOCK_BYTES) != 0u) ||
	    ((geometry->disk_bytes % GTA4L_EMMC_STORE_BLOCK_BYTES) != 0u)) {
		return gta4l_emmc_store_fail(reason,
		    GTA4L_EMMC_STORE_ALIGNMENT);
	}
	if (geometry->partition_last_lba == UINT64_MAX) {
		/* last - first + 1 cannot be represented. */
		return gta4l_emmc_store_fail(reason,
		    GTA4L_EMMC_STORE_OVERFLOW);
	}
	sectors = (geometry->partition_last_lba -
	    geometry->partition_first_lba) + 1u;
	usable = sectors / GTA4L_EMMC_STORE_SECTORS_PER_BLOCK;
	if (usable == 0u) {
		return gta4l_emmc_store_fail(reason, GTA4L_EMMC_STORE_SIZE);
	}

	pages = geometry->disk_bytes / GTA4L_EMMC_STORE_BLOCK_BYTES;
	if ((gta4l_emmc_store_mul(pages,
	    GTA4L_EMMC_STORE_RECORD_BYTES, &record_bytes) != 0) ||
	    (gta4l_emmc_store_add(record_bytes,
	    GTA4L_EMMC_STORE_BLOCK_BYTES - 1u, &record_bytes) != 0)) {
		return gta4l_emmc_store_fail(reason,
		    GTA4L_EMMC_STORE_OVERFLOW);
	}
	record_area = record_bytes / GTA4L_EMMC_STORE_BLOCK_BYTES;
	if (gta4l_emmc_store_mul(record_area, 2u,
	    &record_blocks) != 0) {
		return gta4l_emmc_store_fail(reason,
		    GTA4L_EMMC_STORE_OVERFLOW);
	}
	blocks = 0u;
	if ((gta4l_emmc_store_add(GTA4L_EMMC_STORE_HEADER_BLOCKS,
	    record_blocks, &blocks) != 0) ||
	    (gta4l_emmc_store_mul(pages, 2u, &record_blocks) != 0) ||
	    (gta4l_emmc_store_add(blocks, record_blocks, &blocks) != 0)) {
		return gta4l_emmc_store_fail(reason,
		    GTA4L_EMMC_STORE_OVERFLOW);
	}
	root_blocks = geometry->root_image_bytes /
	    GTA4L_EMMC_STORE_BLOCK_BYTES;

	needed = root_blocks;
	if ((gta4l_emmc_store_add(needed, geometry->guard_blocks,
	    &needed) != 0) ||
	    (gta4l_emmc_store_add(needed, blocks, &needed) != 0) ||
	    (gta4l_emmc_store_add(needed, geometry->reserve_blocks,
	    &needed) != 0)) {
		return gta4l_emmc_store_fail(reason,
		    GTA4L_EMMC_STORE_OVERFLOW);
	}
	if (needed > usable) {
		return gta4l_emmc_store_fail(reason, GTA4L_EMMC_STORE_SIZE);
	}
	first_block = usable - geometry->reserve_blocks - blocks;
	if (first_block < (root_blocks + geometry->guard_blocks)) {
		return gta4l_emmc_store_fail(reason,
		    GTA4L_EMMC_STORE_GUARD);
	}
	if (gta4l_emmc_store_mul(first_block,
	    GTA4L_EMMC_STORE_SECTORS_PER_BLOCK, &block_sectors) != 0) {
		return gta4l_emmc_store_fail(reason,
		    GTA4L_EMMC_STORE_OVERFLOW);
	}
	if (gta4l_emmc_store_add(geometry->partition_first_lba,
	    block_sectors, &first_lba) != 0) {
		return gta4l_emmc_store_fail(reason,
		    GTA4L_EMMC_STORE_OVERFLOW);
	}
	if ((gta4l_emmc_store_mul(blocks,
	    GTA4L_EMMC_STORE_SECTORS_PER_BLOCK, &block_sectors) != 0) ||
	    (block_sectors == 0u) ||
	    (gta4l_emmc_store_add(first_lba, block_sectors - 1u,
	    &last_lba) != 0)) {
		return gta4l_emmc_store_fail(reason,
		    GTA4L_EMMC_STORE_OVERFLOW);
	}
	if (last_lba > geometry->partition_last_lba) {
		return gta4l_emmc_store_fail(reason, GTA4L_EMMC_STORE_SIZE);
	}

	plan->usable_blocks = usable;
	plan->first_block = first_block;
	plan->blocks = blocks;
	plan->first_lba = first_lba;
	plan->last_lba = last_lba;
	return 1;
}

int
gta4l_emmc_store_pages(uint64_t blocks, uint64_t *pages)
{
	uint64_t candidate;
	uint64_t area;
	uint64_t bytes;
	uint64_t used;
	unsigned index;

	if ((pages == 0) || (blocks <= 1u)) {
		return 0;
	}
	candidate = (blocks - 1u) / 2u;
	for (index = 0u; index < 5u; index++) {
		if ((gta4l_emmc_store_mul(candidate,
		    GTA4L_EMMC_STORE_RECORD_BYTES, &bytes) != 0) ||
		    (gta4l_emmc_store_add(bytes,
		    GTA4L_EMMC_STORE_BLOCK_BYTES - 1u, &bytes) != 0)) {
			return 0;
		}
		area = bytes / GTA4L_EMMC_STORE_BLOCK_BYTES;
		if (gta4l_emmc_store_mul(area, 2u, &used) != 0 ||
		    blocks <= (1u + used)) {
			return 0;
		}
		candidate = (blocks - 1u - used) / 2u;
	}
	if (candidate == 0u) {
		return 0;
	}
	if ((gta4l_emmc_store_mul(candidate,
	    GTA4L_EMMC_STORE_RECORD_BYTES, &bytes) != 0) ||
	    (gta4l_emmc_store_add(bytes,
	    GTA4L_EMMC_STORE_BLOCK_BYTES - 1u, &bytes) != 0)) {
		return 0;
	}
	area = bytes / GTA4L_EMMC_STORE_BLOCK_BYTES;
	if ((gta4l_emmc_store_mul(area, 2u, &used) != 0) ||
	    (gta4l_emmc_store_add(used, 1u, &used) != 0) ||
	    (gta4l_emmc_store_mul(candidate, 2u, &bytes) != 0) ||
	    (gta4l_emmc_store_add(used, bytes, &used) != 0) ||
	    (used != blocks)) {
		return 0;
	}
	*pages = candidate;
	return 1;
}

static uint32_t
gta4l_emmc_store_get32(const uint8_t *p)
{
	uint32_t value = 0;
	int index;

	for (index = 3; index >= 0; index--) {
		value = (value << 8) | p[index];
	}
	return value;
}

static uint64_t
gta4l_emmc_store_get64(const uint8_t *p)
{
	uint64_t value = 0;
	int index;

	for (index = 7; index >= 0; index--) {
		value = (value << 8) | p[index];
	}
	return value;
}

/* Same reflected CRC-32 as RamBlock's PersistOverlay.h. */
static uint32_t
gta4l_emmc_store_crc32(const uint8_t *data, size_t bytes)
{
	uint32_t crc = 0xffffffffu;
	size_t index;
	unsigned bit;

	for (index = 0u; index < bytes; index++) {
		crc ^= data[index];
		for (bit = 0u; bit < 8u; bit++) {
			crc = (crc >> 1) ^
			    (0xedb88320u & (0u - (crc & 1u)));
		}
	}
	return ~crc;
}

int
gta4l_emmc_store_header_state(const uint8_t *block, uint32_t bytes,
    uint64_t pages, const uint8_t seed[32])
{
	uint32_t index;

	if ((block == 0) || (seed == 0) ||
	    (bytes < GTA4L_EMMC_STORE_HEADER_BYTES)) {
		return GTA4L_EMMC_STORE_HEADER_DAMAGED;
	}
	if (memcmp(block, "SHNGDATA", 8u) != 0) {
		for (index = 0u; index < bytes; index++) {
			if (block[index] != 0u) {
				return GTA4L_EMMC_STORE_HEADER_FOREIGN;
			}
		}
		return GTA4L_EMMC_STORE_HEADER_BLANK;
	}
	if ((gta4l_emmc_store_get32(block + 8u) !=
	    GTA4L_EMMC_STORE_HEADER_VERSION) ||
	    (gta4l_emmc_store_get32(block + 12u) !=
	    GTA4L_EMMC_STORE_HEADER_BYTES) ||
	    (gta4l_emmc_store_get32(block +
	    GTA4L_EMMC_STORE_HEADER_CRC_OFF) !=
	    gta4l_emmc_store_crc32(block,
	    GTA4L_EMMC_STORE_HEADER_CRC_BYTES))) {
		return GTA4L_EMMC_STORE_HEADER_DAMAGED;
	}
	if ((gta4l_emmc_store_get64(block +
	    GTA4L_EMMC_STORE_HEADER_PAGES_OFF) != pages) ||
	    (memcmp(block + GTA4L_EMMC_STORE_HEADER_SEED_OFF, seed,
	    32u) != 0)) {
		return GTA4L_EMMC_STORE_HEADER_OTHER_SEED;
	}
	return GTA4L_EMMC_STORE_HEADER_VALID;
}

int
gta4l_emmc_store_mode_allows(uint32_t mode, uint32_t header_state)
{
	switch (mode) {
	case 1u:
		return 1;
	case 2u:
		return header_state == GTA4L_EMMC_STORE_HEADER_BLANK;
	case 3u:
		return header_state == GTA4L_EMMC_STORE_HEADER_VALID;
	default:
		return 0;
	}
}

int
gta4l_emmc_store_extent(const struct gta4l_emmc_store_plan *plan,
    uint64_t relative_block, uint32_t block_count, uint32_t mode,
    uint64_t *first_lba, uint64_t *last_lba, uint32_t *reason)
{
	uint64_t offset;
	uint64_t run;
	uint64_t first;
	uint64_t last;

	if (reason != 0) {
		*reason = GTA4L_EMMC_STORE_OK;
	}
	if ((plan == 0) || (first_lba == 0) || (last_lba == 0) ||
	    (block_count == 0u)) {
		return gta4l_emmc_store_fail(reason,
		    GTA4L_EMMC_STORE_BAD_ARGUMENT);
	}
	if ((mode != 1u) && (mode != 2u)) {
		return gta4l_emmc_store_fail(reason,
		    GTA4L_EMMC_STORE_NOT_WRITABLE);
	}
	if (relative_block >= plan->blocks) {
		return gta4l_emmc_store_fail(reason,
		    GTA4L_EMMC_STORE_OUT_OF_RANGE);
	}
	if ((uint64_t)block_count > plan->blocks - relative_block) {
		return gta4l_emmc_store_fail(reason,
		    GTA4L_EMMC_STORE_OUT_OF_RANGE);
	}
	if ((gta4l_emmc_store_mul(relative_block,
	    GTA4L_EMMC_STORE_SECTORS_PER_BLOCK, &offset) != 0) ||
	    (gta4l_emmc_store_mul(block_count,
	    GTA4L_EMMC_STORE_SECTORS_PER_BLOCK, &run) != 0) ||
	    (run == 0u) ||
	    (gta4l_emmc_store_add(plan->first_lba, offset, &first) != 0) ||
	    (gta4l_emmc_store_add(first, run - 1u, &last) != 0)) {
		return gta4l_emmc_store_fail(reason,
		    GTA4L_EMMC_STORE_OVERFLOW);
	}
	if (last > plan->last_lba) {
		return gta4l_emmc_store_fail(reason,
		    GTA4L_EMMC_STORE_OUT_OF_RANGE);
	}
	*first_lba = first;
	*last_lba = last;
	return 1;
}

int
gta4l_emmc_store_sector(const struct gta4l_emmc_store_plan *plan,
    uint64_t lba, uint32_t sectors, uint32_t mode, uint32_t *reason)
{
	uint64_t last;

	if (reason != 0) {
		*reason = GTA4L_EMMC_STORE_OK;
	}
	if ((plan == 0) || (sectors == 0u)) {
		return gta4l_emmc_store_fail(reason,
		    GTA4L_EMMC_STORE_BAD_ARGUMENT);
	}
	if ((mode != 1u) && (mode != 2u)) {
		return gta4l_emmc_store_fail(reason,
		    GTA4L_EMMC_STORE_NOT_WRITABLE);
	}
	if (lba < plan->first_lba) {
		return gta4l_emmc_store_fail(reason,
		    GTA4L_EMMC_STORE_OUT_OF_RANGE);
	}
	if (gta4l_emmc_store_add(lba, (uint64_t)sectors - 1u, &last) != 0) {
		return gta4l_emmc_store_fail(reason,
		    GTA4L_EMMC_STORE_OVERFLOW);
	}
	if (last > plan->last_lba) {
		return gta4l_emmc_store_fail(reason,
		    GTA4L_EMMC_STORE_OUT_OF_RANGE);
	}
	return 1;
}

const char *
gta4l_emmc_store_reason_string(uint32_t reason)
{
	switch (reason) {
	case GTA4L_EMMC_STORE_OK:
		return "ok";
	case GTA4L_EMMC_STORE_BAD_ARGUMENT:
		return "bad argument";
	case GTA4L_EMMC_STORE_GEOMETRY:
		return "geometry";
	case GTA4L_EMMC_STORE_ALIGNMENT:
		return "alignment";
	case GTA4L_EMMC_STORE_OVERFLOW:
		return "overflow";
	case GTA4L_EMMC_STORE_SIZE:
		return "size";
	case GTA4L_EMMC_STORE_GUARD:
		return "guard";
	case GTA4L_EMMC_STORE_NOT_WRITABLE:
		return "not writable";
	case GTA4L_EMMC_STORE_OUT_OF_RANGE:
		return "out of range";
	default:
		return "unknown";
	}
}
