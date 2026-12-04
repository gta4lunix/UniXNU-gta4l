// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Host driver for the portable gta4l Data-store policy. It prints one line
// per invocation so the Python test can assert accept/deny and the exact
// reason without touching a device.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "Gta4lEmmcStore.h"

static int
usage(void)
{
	fprintf(stderr,
	    "usage: harness plan FIRST LAST ROOT DISK RESERVE GUARD\n"
	    "       harness extent FIRST LAST ROOT DISK RESERVE GUARD "
	    "REL COUNT MODE\n"
	    "       harness sector FIRST LAST ROOT DISK RESERVE GUARD "
	    "LBA SECTORS MODE\n"
	    "       harness pages BLOCKS\n"
	    "       harness header STATE MODE\n"
	    "       harness reason N\n");
	return 2;
}

static uint64_t
arg(const char *text)
{
	return strtoull(text, 0, 0);
}

static uint32_t
crc32(const uint8_t *data, size_t bytes)
{
	uint32_t crc = 0xffffffffu;
	size_t index;
	unsigned bit;

	for (index = 0; index < bytes; index++) {
		crc ^= data[index];
		for (bit = 0; bit < 8u; bit++) {
			crc = (crc >> 1) ^
			    (0xedb88320u & (0u - (crc & 1u)));
		}
	}
	return ~crc;
}

static void
put32(uint8_t *p, uint32_t value)
{
	unsigned index;

	for (index = 0; index < 4u; index++) {
		p[index] = (uint8_t)(value >> (8u * index));
	}
}

static void
put64(uint8_t *p, uint64_t value)
{
	unsigned index;

	for (index = 0; index < 8u; index++) {
		p[index] = (uint8_t)(value >> (8u * index));
	}
}

static void
encode_header(uint8_t *block, uint64_t pages, const uint8_t seed[32])
{
	memset(block, 0, GTA4L_EMMC_STORE_BLOCK_BYTES);
	memcpy(block, "SHNGDATA", 8);
	put32(block + 8, 2u);
	put32(block + 12, GTA4L_EMMC_STORE_HEADER_BYTES);
	put64(block + 16, pages);
	memcpy(block + 24, seed, 32);
	put32(block + 56, 5u);
	put32(block + 60, crc32(block,
	    GTA4L_EMMC_STORE_HEADER_CRC_BYTES));
}

static int
build(char *const *argv, struct gta4l_emmc_store_plan *plan, uint32_t *reason)
{
	struct gta4l_emmc_store_geometry geometry;

	memset(&geometry, 0, sizeof(geometry));
	geometry.partition_first_lba = arg(argv[2]);
	geometry.partition_last_lba = arg(argv[3]);
	geometry.root_image_bytes = arg(argv[4]);
	geometry.disk_bytes = arg(argv[5]);
	geometry.reserve_blocks = (uint32_t)arg(argv[6]);
	geometry.guard_blocks = (uint32_t)arg(argv[7]);
	return gta4l_emmc_store_plan_build(&geometry, plan, reason);
}

int
main(int argc, char **argv)
{
	struct gta4l_emmc_store_plan plan;
	uint32_t reason = GTA4L_EMMC_STORE_OK;
	int ok;

	if (argc < 2) {
		return usage();
	}
	if (strcmp(argv[1], "pages") == 0) {
		uint64_t pages = 0;

		if (argc != 3) {
			return usage();
		}
		if (gta4l_emmc_store_pages(arg(argv[2]), &pages) != 0) {
			printf("ok pages=%llu\n",
			    (unsigned long long)pages);
		} else {
			printf("deny\n");
		}
		return 0;
	}
	if (strcmp(argv[1], "header") == 0) {
		uint8_t block[GTA4L_EMMC_STORE_BLOCK_BYTES];
		uint8_t seed[32];
		uint8_t other[32];
		uint64_t state = 0;
		unsigned index;
		unsigned kind;

		if (argc != 4) {
			return usage();
		}
		kind = (unsigned)arg(argv[2]);
		for (index = 0; index < 32u; index++) {
			seed[index] = (uint8_t)index;
			other[index] = (uint8_t)index;
		}
		other[0] ^= 1u;
		memset(block, 0, sizeof(block));
		if (kind == 0u) {
			encode_header(block, 1024u, seed);
		} else if (kind == 2u) {
			/* CRC-only corruption: the generation byte is covered
			 * by the CRC but no other check. */
			encode_header(block, 1024u, seed);
			block[56] ^= 1u;
		} else if (kind == 3u) {
			encode_header(block, 1024u, other);
		} else if (kind == 4u) {
			encode_header(block, 1025u, seed);
		} else if (kind == 5u) {
			/* No magic but non-zero bytes: foreign, not blank. */
			block[100] = 1u;
		}
		state = (uint64_t)gta4l_emmc_store_header_state(block,
		    (uint32_t)sizeof(block), 1024u, seed);
		printf("ok state=%llu allow=%d\n",
		    (unsigned long long)state,
		    gta4l_emmc_store_mode_allows((uint32_t)arg(argv[3]),
		    (uint32_t)state));
		return 0;
	}
	if (strcmp(argv[1], "reason") == 0) {
		if (argc != 3) {
			return usage();
		}
		printf("%s\n", gta4l_emmc_store_reason_string(
		    (uint32_t)arg(argv[2])));
		return 0;
	}
	if (argc < 8) {
		return usage();
	}
	if (strcmp(argv[1], "plan") == 0) {
		if (argc != 8) {
			return usage();
		}
		ok = build(argv, &plan, &reason);
		if (ok == 0) {
			printf("deny reason=%u text=%s\n", reason,
			    gta4l_emmc_store_reason_string(reason));
			return 0;
		}
		printf("ok first_block=%llu blocks=%llu first_lba=%llu "
		    "last_lba=%llu usable=%llu\n",
		    (unsigned long long)plan.first_block,
		    (unsigned long long)plan.blocks,
		    (unsigned long long)plan.first_lba,
		    (unsigned long long)plan.last_lba,
		    (unsigned long long)plan.usable_blocks);
		return 0;
	}
	if (strcmp(argv[1], "extent") == 0) {
		uint64_t first = 0;
		uint64_t last = 0;

		if (argc != 11) {
			return usage();
		}
		if (build(argv, &plan, &reason) == 0) {
			printf("deny reason=%u text=%s\n", reason,
			    gta4l_emmc_store_reason_string(reason));
			return 0;
		}
		ok = gta4l_emmc_store_extent(&plan,
		    arg(argv[8]), (uint32_t)arg(argv[9]),
		    (uint32_t)arg(argv[10]), &first, &last, &reason);
		if (ok == 0) {
			printf("deny reason=%u text=%s\n", reason,
			    gta4l_emmc_store_reason_string(reason));
			return 0;
		}
		printf("ok first=%llu last=%llu\n",
		    (unsigned long long)first, (unsigned long long)last);
		return 0;
	}
	if (strcmp(argv[1], "sector") == 0) {
		if (argc != 11) {
			return usage();
		}
		if (build(argv, &plan, &reason) == 0) {
			printf("deny reason=%u text=%s\n", reason,
			    gta4l_emmc_store_reason_string(reason));
			return 0;
		}
		ok = gta4l_emmc_store_sector(&plan, arg(argv[8]),
		    (uint32_t)arg(argv[9]), (uint32_t)arg(argv[10]), &reason);
		if (ok == 0) {
			printf("deny reason=%u text=%s\n", reason,
			    gta4l_emmc_store_reason_string(reason));
			return 0;
		}
		printf("ok\n");
		return 0;
	}
	return usage();
}
