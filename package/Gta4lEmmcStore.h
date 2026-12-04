// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Portable gta4l Data-store layout and authorization policy.
//
// This file performs no I/O. It decides whether a relative store request can
// become an absolute eMMC sector range, and refuses everything else. The
// interval is fixed: one 4096-byte header, two commit records per page and two page
// slots, placed immediately below a fixed reserve at the end of userdata,
// clear of the padded SHNGROOT image and its guard. The transport that would
// consume an authorized sector lives in Gta4lEmmc.c and is not enabled by
// this module.
//
// The RamBlock overlay contract is unchanged: callers address 4096-byte
// store blocks relative to the window, and a write returns only after the
// blocks are durable. The store never names an absolute LBA through a boot
// argument or an I/O consumer.

#ifndef GTA4L_EMMC_STORE_H
#define GTA4L_EMMC_STORE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GTA4L_EMMC_STORE_BLOCK_BYTES 4096u
#define GTA4L_EMMC_STORE_SECTOR_BYTES 512u
#define GTA4L_EMMC_STORE_SECTORS_PER_BLOCK \
	(GTA4L_EMMC_STORE_BLOCK_BYTES / GTA4L_EMMC_STORE_SECTOR_BYTES)
#define GTA4L_EMMC_STORE_HEADER_BLOCKS 1u
#define GTA4L_EMMC_STORE_RECORD_BYTES 16u
#define GTA4L_EMMC_STORE_BITMAP_BITS_PER_BLOCK (8u * GTA4L_EMMC_STORE_BLOCK_BYTES)
#define GTA4L_EMMC_STORE_DEFAULT_RESERVE_MIB 1024u
#define GTA4L_EMMC_STORE_DEFAULT_GUARD_MIB 4u
#define GTA4L_EMMC_STORE_RESERVE_BLOCKS \
	(GTA4L_EMMC_STORE_DEFAULT_RESERVE_MIB * \
	(1024u * 1024u / GTA4L_EMMC_STORE_BLOCK_BYTES))
#define GTA4L_EMMC_STORE_GUARD_BLOCKS \
	(GTA4L_EMMC_STORE_DEFAULT_GUARD_MIB * \
	(1024u * 1024u / GTA4L_EMMC_STORE_BLOCK_BYTES))

enum gta4l_emmc_store_result {
	GTA4L_EMMC_STORE_OK = 0,
	GTA4L_EMMC_STORE_BAD_ARGUMENT = 1,
	GTA4L_EMMC_STORE_GEOMETRY = 2,
	GTA4L_EMMC_STORE_ALIGNMENT = 3,
	GTA4L_EMMC_STORE_OVERFLOW = 4,
	GTA4L_EMMC_STORE_SIZE = 5,
	GTA4L_EMMC_STORE_GUARD = 6,
	GTA4L_EMMC_STORE_NOT_WRITABLE = 7,
	GTA4L_EMMC_STORE_OUT_OF_RANGE = 8
};

/* Board inputs. The partition is in 512-byte sectors, the root image is the
 * manifest image_bytes (4096-byte aligned) and disk_bytes is the logical size
 * of the Data seed, not the RAM it occupies. */
struct gta4l_emmc_store_geometry {
	uint64_t partition_first_lba;
	uint64_t partition_last_lba;
	uint64_t root_image_bytes;
	uint64_t disk_bytes;
	uint32_t reserve_blocks;
	uint32_t guard_blocks;
};

struct gta4l_emmc_store_plan {
	uint64_t usable_blocks;
	uint64_t first_block;
	uint64_t blocks;
	uint64_t first_lba;
	uint64_t last_lba;
};

/* Build the fixed plan. Returns 1 and fills plan on success, 0 and sets
 * reason on refusal. A plan is valid only for the geometry it was built
 * from; callers rebuild it rather than adjusting fields. */
int gta4l_emmc_store_plan_build(const struct gta4l_emmc_store_geometry *geometry,
    struct gta4l_emmc_store_plan *plan, uint32_t *reason);

/* Invert RamBlock's windowBlocks(pages) = 1 + bitmap + pages. Returns 1 and
 * the page count when `blocks` is exactly one such window, 0 otherwise. */
int gta4l_emmc_store_pages(uint64_t blocks, uint64_t *pages);

/* RamBlock overlay header at window block 0 (PersistOverlay.h):
 * "SHNGDATA", version 1, 64 header bytes, page count, seed SHA-256,
 * generation and CRC32 of the first 60 bytes. */
#define GTA4L_EMMC_STORE_HEADER_VERSION 2u
#define GTA4L_EMMC_STORE_HEADER_BYTES 64u
#define GTA4L_EMMC_STORE_HEADER_PAGES_OFF 16u
#define GTA4L_EMMC_STORE_HEADER_SEED_OFF 24u
#define GTA4L_EMMC_STORE_HEADER_CRC_OFF 60u
#define GTA4L_EMMC_STORE_HEADER_CRC_BYTES 60u

enum gta4l_emmc_store_header_state {
	GTA4L_EMMC_STORE_HEADER_VALID = 0,
	GTA4L_EMMC_STORE_HEADER_BLANK = 1,
	GTA4L_EMMC_STORE_HEADER_DAMAGED = 2,
	GTA4L_EMMC_STORE_HEADER_OTHER_SEED = 3,
	GTA4L_EMMC_STORE_HEADER_FOREIGN = 4
};

/* Classify the whole 4 KiB header block against the exact pages and seed
 * digest. BLANK means no magic and every byte zero; FOREIGN means no magic
 * but non-zero bytes, which initialization must not overwrite. DAMAGED
 * covers a bad version, size or CRC; OTHER_SEED covers a valid header made
 * for another page count or seed. */
int gta4l_emmc_store_header_state(const uint8_t *block, uint32_t bytes,
    uint64_t pages, const uint8_t seed[32]);

/* 1 read-only survey accepts any header; 2 initialize accepts only BLANK;
 * 3 resume accepts only VALID. Everything else refuses. The caller still has
 * to keep RamBlock from initializing on a refusal. */
int gta4l_emmc_store_mode_allows(uint32_t mode, uint32_t header_state);

/* Convert one relative store request to an inclusive absolute sector range.
 * `mode` is the armed store mode: 1 read-only survey, 2 read-write. Zero or
 * an unknown value is refused before any arithmetic is used to authorize the
 * request. The caller enforces direction (writes only in mode 2). */
int gta4l_emmc_store_extent(const struct gta4l_emmc_store_plan *plan,
    uint64_t relative_block, uint32_t block_count, uint32_t mode,
    uint64_t *first_lba, uint64_t *last_lba, uint32_t *reason);

/* Second bound check immediately before a media command. Accepts any sector
 * range inside the plan; alignment is a property of the plan, not of each
 * command. */
int gta4l_emmc_store_sector(const struct gta4l_emmc_store_plan *plan,
    uint64_t lba, uint32_t sectors, uint32_t mode, uint32_t *reason);

/* Stable text for diagnostics and tests. Never returns NULL. */
const char *gta4l_emmc_store_reason_string(uint32_t reason);

#ifdef __cplusplus
}
#endif

#endif /* GTA4L_EMMC_STORE_H */
