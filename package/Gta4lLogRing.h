// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Portable gta4l eMMC log-window layout and ring codecs.
//
// The window is the last 4096 4 KiB blocks of userdata, inside the Data
// store's 1024 MiB tail reserve and above every block the store can name.
// Two header slots alternate by generation so a torn or interrupted header
// write leaves the previous boot's header readable; data blocks after them
// carry a generation and a sequence number, so the reader reconstructs the
// newest run without trusting a header write order.
//
// This file performs no I/O and knows no controller register.

#ifndef GTA4L_LOG_RING_H
#define GTA4L_LOG_RING_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GTA4L_LOG_BLOCK_BYTES 4096u
#define GTA4L_LOG_SECTOR_BYTES 512u
#define GTA4L_LOG_SECTORS_PER_BLOCK \
	(GTA4L_LOG_BLOCK_BYTES / GTA4L_LOG_SECTOR_BYTES)
#define GTA4L_LOG_WINDOW_BLOCKS 4096u
#define GTA4L_LOG_HEADER_BLOCKS 2u
#define GTA4L_LOG_DATA_BLOCKS \
	(GTA4L_LOG_WINDOW_BLOCKS - GTA4L_LOG_HEADER_BLOCKS)
#define GTA4L_LOG_HEADER_BYTES 64u
#define GTA4L_LOG_BLOCK_HEADER_BYTES 32u
#define GTA4L_LOG_PAYLOAD_BYTES \
	(GTA4L_LOG_BLOCK_BYTES - GTA4L_LOG_BLOCK_HEADER_BYTES)

/* Same numbering as the store policy so a diagnostic line can print one
 * reason vocabulary for both regions. */
enum gta4l_log_result {
	GTA4L_LOG_OK = 0,
	GTA4L_LOG_BAD_ARGUMENT = 1,
	GTA4L_LOG_GEOMETRY = 2,
	GTA4L_LOG_ALIGNMENT = 3,
	GTA4L_LOG_OVERFLOW = 4,
	GTA4L_LOG_SIZE = 5,
	GTA4L_LOG_GUARD = 6,
	GTA4L_LOG_OUT_OF_RANGE = 8,
	GTA4L_LOG_MEDIA = 9
};

struct gta4l_log_geometry {
	uint64_t partition_first_lba;
	uint64_t partition_last_lba;
	uint64_t root_image_bytes;
	uint32_t reserve_blocks;
	uint32_t guard_blocks;
};

struct gta4l_log_plan {
	uint64_t usable_blocks;
	uint64_t first_block;
	uint64_t window_blocks;
	uint64_t first_lba;
	uint64_t last_lba;
};

/* Build the window at the end of userdata. Returns 1 and fills plan, or 0
 * and sets reason. The window must sit entirely inside the reserve, above
 * the padded root image and its guard; anything else refuses. */
int gta4l_log_plan_build(const struct gta4l_log_geometry *geometry,
    struct gta4l_log_plan *plan, uint32_t *reason);

/* Fail-closed check immediately before a media command. */
int gta4l_log_sector(const struct gta4l_log_plan *plan, uint64_t lba,
    uint32_t sectors, uint32_t *reason);

/* One contiguous run of new msgbuf bytes. Returns 1 and fills chunk, or 0
 * when the ring holds no new bytes between next_off and bufx. `max_bytes`
 * caps the run and a run never crosses the buffer end. */
struct gta4l_log_chunk {
	uint32_t offset;
	uint32_t bytes;
};

int gta4l_log_chunk_next(uint32_t capacity, uint32_t next_off,
    uint32_t bufx, uint32_t max_bytes, struct gta4l_log_chunk *chunk);

/* First byte of the retained text at boot: just after the last zero in the
 * ring, or bufx itself when the whole ring already holds text. */
uint32_t gta4l_log_text_start(const uint8_t *buffer, uint32_t capacity,
    uint32_t bufx);

/* EFI-style reflected CRC32 (polynomial 0xEDB88320, seed and final xor
 * 0xFFFFFFFF) over the given bytes. */
uint32_t gta4l_log_crc32(const uint8_t *data, uint32_t bytes);

#define GTA4L_LOG_HEADER_MAGIC 0x484C3447u /* "G4LH" on media */
#define GTA4L_LOG_BLOCK_MAGIC 0x424C3447u /* "G4LB" on media */
#define GTA4L_LOG_VERSION 1u
#define GTA4L_LOG_HEADER_CRC_BYTES 60u
#define GTA4L_LOG_HEADER_CRC_OFF 60u
#define GTA4L_LOG_HEADER_SLOT_GENERATION 8u
#define GTA4L_LOG_HEADER_SLOT_FIRST_LBA 16u
#define GTA4L_LOG_HEADER_SLOT_WINDOW_BLOCKS 24u
#define GTA4L_LOG_HEADER_SLOT_DATA_BLOCKS 28u
#define GTA4L_LOG_HEADER_SLOT_SEQ 32u
#define GTA4L_LOG_HEADER_SLOT_BLOCK_BYTES 36u
#define GTA4L_LOG_HEADER_SLOT_PAYLOAD_BYTES 40u
#define GTA4L_LOG_BLOCK_SLOT_GENERATION 8u
#define GTA4L_LOG_BLOCK_SLOT_SEQ 12u
#define GTA4L_LOG_BLOCK_SLOT_MSGBUF_OFFSET 16u
#define GTA4L_LOG_BLOCK_SLOT_BYTES 20u
#define GTA4L_LOG_BLOCK_SLOT_FLAGS 22u
#define GTA4L_LOG_BLOCK_SLOT_CRC 24u

#define GTA4L_LOG_FLAG_TRUNCATED 1u
#define GTA4L_LOG_FLAG_START 2u

struct gta4l_log_header {
	uint32_t generation;
	uint64_t first_lba;
	uint32_t window_blocks;
	uint32_t data_blocks;
	uint32_t seq;
};

struct gta4l_log_block {
	uint32_t generation;
	uint32_t seq;
	uint32_t msgbuf_offset;
	uint16_t bytes;
	uint16_t flags;
};

/* Fill one 4 KiB header block. Returns the slot index the generation maps
 * to, or 0xFFFFFFFF on a bad argument. */
uint32_t gta4l_log_header_encode(const struct gta4l_log_header *header,
    uint8_t *block);

/* Validate a header block. Returns 1 and fills header, or 0. */
int gta4l_log_header_decode(const uint8_t *block,
    struct gta4l_log_header *header);

/* Pick the valid header with the highest generation from the two slots.
 * Returns 1 and fills header and slot, or 0 when neither slot is valid. */
int gta4l_log_header_newest(const uint8_t *slot_a, const uint8_t *slot_b,
    struct gta4l_log_header *header, uint32_t *slot);

/* Fill one 4 KiB data block from the payload. Returns 1, or 0 on a bad
 * argument. */
int gta4l_log_block_encode(const struct gta4l_log_block *block,
    const uint8_t *payload, uint8_t *out);

/* Validate a data block and return its payload pointer. Returns 1, or 0. */
int gta4l_log_block_decode(const uint8_t *block,
    struct gta4l_log_block *out, const uint8_t **payload);

/* Block index inside the window for a sequence number. */
uint32_t gta4l_log_block_slot(uint32_t seq);

/* Stable text for diagnostics and tests. Never returns NULL. */
const char *gta4l_log_reason_string(uint32_t reason);

#ifdef __cplusplus
}
#endif

#endif /* GTA4L_LOG_RING_H */
