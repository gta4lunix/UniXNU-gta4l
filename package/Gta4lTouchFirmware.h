// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Portable gta4l touch-firmware container layout.
//
// The container lives in the first 4 MiB of the Data store's 1024 MiB tail
// reserve, directly above the store and far below the log window. It carries
// the panel blobs copied from the tablet's own vendor partition, so the boot
// image does not redistribute Samsung firmware. A blob is accepted only when
// its SHA-256 matches a hash pinned here; the pinned hashes identify the
// firmware, they do not contain it.
//
// This file performs no I/O and knows no controller register.

#ifndef GTA4L_TOUCH_FIRMWARE_H
#define GTA4L_TOUCH_FIRMWARE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GTA4L_TOUCH_FW_BLOCK_BYTES 4096u
#define GTA4L_TOUCH_FW_SECTOR_BYTES 512u
#define GTA4L_TOUCH_FW_SECTORS_PER_BLOCK \
	(GTA4L_TOUCH_FW_BLOCK_BYTES / GTA4L_TOUCH_FW_SECTOR_BYTES)
#define GTA4L_TOUCH_FW_WINDOW_BLOCKS 1024u
#define GTA4L_TOUCH_FW_WINDOW_BYTES \
	(GTA4L_TOUCH_FW_WINDOW_BLOCKS * GTA4L_TOUCH_FW_BLOCK_BYTES)
#define GTA4L_TOUCH_FW_NAME_BYTES 40u
#define GTA4L_TOUCH_FW_PANEL_BYTES 24u
#define GTA4L_TOUCH_FW_MAX_ENTRIES 32u
#define GTA4L_TOUCH_FW_ENTRY_BYTES \
	(GTA4L_TOUCH_FW_NAME_BYTES + 4u + 4u + 32u)
#define GTA4L_TOUCH_FW_HEADER_BYTES 64u
#define GTA4L_TOUCH_FW_ENTRIES_OFF 64u
#define GTA4L_TOUCH_FW_MAX_BLOB_BYTES \
	(GTA4L_TOUCH_FW_WINDOW_BYTES - GTA4L_TOUCH_FW_BLOCK_BYTES)

#define GTA4L_TOUCH_FW_MAGIC 0x46543447u /* "G4TF" on media */
#define GTA4L_TOUCH_FW_VERSION 2u
/* The whole header block, entry table included, is covered: the CRC sits
 * in the last four bytes of the 4 KiB block. */
#define GTA4L_TOUCH_FW_HEADER_CRC_BYTES (GTA4L_TOUCH_FW_BLOCK_BYTES - 4u)
#define GTA4L_TOUCH_FW_HEADER_CRC_OFF (GTA4L_TOUCH_FW_BLOCK_BYTES - 4u)
#define GTA4L_TOUCH_FW_HEADER_SLOT_MAGIC 0u
#define GTA4L_TOUCH_FW_HEADER_SLOT_VERSION 4u
#define GTA4L_TOUCH_FW_HEADER_SLOT_BYTES 8u
#define GTA4L_TOUCH_FW_HEADER_SLOT_ENTRIES 12u
#define GTA4L_TOUCH_FW_HEADER_SLOT_PANEL 16u
#define GTA4L_TOUCH_FW_HEADER_SLOT_USED 40u
#define GTA4L_TOUCH_FW_HEADER_SLOT_WINDOW 44u
#define GTA4L_TOUCH_FW_ENTRY_SLOT_NAME 0u
#define GTA4L_TOUCH_FW_ENTRY_SLOT_OFFSET 40u
#define GTA4L_TOUCH_FW_ENTRY_SLOT_BYTES 44u
#define GTA4L_TOUCH_FW_ENTRY_SLOT_SHA256 48u

enum gta4l_touch_fw_result {
	GTA4L_TOUCH_FW_OK = 0,
	GTA4L_TOUCH_FW_BAD_ARGUMENT = 1,
	GTA4L_TOUCH_FW_GEOMETRY = 2,
	GTA4L_TOUCH_FW_ALIGNMENT = 3,
	GTA4L_TOUCH_FW_OVERFLOW = 4,
	GTA4L_TOUCH_FW_SIZE = 5,
	GTA4L_TOUCH_FW_BAD_MAGIC = 6,
	GTA4L_TOUCH_FW_CRC = 7,
	GTA4L_TOUCH_FW_BOUNDS = 8,
	GTA4L_TOUCH_FW_NAME = 9,
	GTA4L_TOUCH_FW_NOT_FOUND = 10,
	GTA4L_TOUCH_FW_UNPINNED = 11,
	GTA4L_TOUCH_FW_HASH = 12
};

struct gta4l_touch_fw_geometry {
	uint64_t partition_first_lba;
	uint64_t partition_last_lba;
	uint32_t reserve_blocks;
};

struct gta4l_touch_fw_plan {
	uint64_t usable_blocks;
	uint64_t first_block;
	uint64_t window_blocks;
	uint64_t first_lba;
	uint64_t last_lba;
};

struct gta4l_touch_fw_header {
	char panel[GTA4L_TOUCH_FW_PANEL_BYTES];
	uint32_t entries;
	uint32_t used_bytes;
};

struct gta4l_touch_fw_entry {
	char name[GTA4L_TOUCH_FW_NAME_BYTES];
	uint32_t offset;
	uint32_t bytes;
	uint8_t sha256[32];
};

/* Build the window at the start of the reserve. The caller keeps it clear of
 * the store (which ends just below the reserve) and of the log window (which
 * sits at the end of userdata). Returns 1 and fills plan, or 0 and sets
 * reason. */
int gta4l_touch_fw_plan_build(const struct gta4l_touch_fw_geometry *geometry,
    struct gta4l_touch_fw_plan *plan, uint32_t *reason);

/* Validate the 4 KiB header block. Returns 1 and fills header, or 0. */
int gta4l_touch_fw_header_parse(const uint8_t *block, uint32_t bytes,
    struct gta4l_touch_fw_header *header, uint32_t *reason);

/* Read entry `index`. Name, offset, size and hash are bounds-checked against
 * the window before they are returned. */
int gta4l_touch_fw_entry_get(const uint8_t *block, uint32_t bytes,
    uint32_t index, struct gta4l_touch_fw_entry *entry, uint32_t *reason);

/* Find an entry by exact file name, e.g. novatek_ts_fw_hlt_auo.bin. */
int gta4l_touch_fw_find(const uint8_t *block, uint32_t bytes,
    const char *name, struct gta4l_touch_fw_entry *entry, uint32_t *reason);

/* 1 when `sha256` is the pinned hash for `name`. An unknown name, or a known
 * name with another hash, returns 0: a container cannot introduce a blob this
 * build never verified. */
int gta4l_touch_fw_hash_pinned(const char *name, const uint8_t sha256[32]);

/* Stable text for diagnostics and tests. Never returns NULL. */
const char *gta4l_touch_fw_reason_string(uint32_t reason);

#ifdef __cplusplus
}
#endif

#endif /* GTA4L_TOUCH_FIRMWARE_H */
