// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Portable gta4l eMMC log-window layout and ring codecs. See the header for
// the contract; this file performs no I/O and knows no controller register.

#include <stddef.h>
#include <string.h>

#include "Gta4lLogRing.h"

static void *
gta4l_log_zero(void *destination, size_t bytes)
{
	return memset(destination, 0, bytes);
}

static int
gta4l_log_fail(uint32_t *reason, uint32_t value)
{
	if (reason != 0) {
		*reason = value;
	}
	return 0;
}

static int
gta4l_log_add(uint64_t a, uint64_t b, uint64_t *out)
{
	if (a > (UINT64_MAX - b)) {
		return 1;
	}
	*out = a + b;
	return 0;
}

static int
gta4l_log_mul(uint64_t a, uint64_t b, uint64_t *out)
{
	if ((a != 0u) && (b > (UINT64_MAX / a))) {
		return 1;
	}
	*out = a * b;
	return 0;
}

int
gta4l_log_plan_build(const struct gta4l_log_geometry *geometry,
    struct gta4l_log_plan *plan, uint32_t *reason)
{
	uint64_t sectors;
	uint64_t usable;
	uint64_t root_blocks;
	uint64_t needed;
	uint64_t first_block;
	uint64_t first_lba;
	uint64_t last_lba;
	uint64_t block_sectors;
	uint64_t window = GTA4L_LOG_WINDOW_BLOCKS;

	if (reason != 0) {
		*reason = GTA4L_LOG_OK;
	}
	if ((geometry == 0) || (plan == 0)) {
		return gta4l_log_fail(reason, GTA4L_LOG_BAD_ARGUMENT);
	}
	gta4l_log_zero(plan, sizeof(*plan));
	if ((geometry->partition_first_lba >= geometry->partition_last_lba) ||
	    (geometry->root_image_bytes == 0u) ||
	    (geometry->reserve_blocks == 0u) ||
	    (geometry->guard_blocks == 0u)) {
		return gta4l_log_fail(reason, GTA4L_LOG_GEOMETRY);
	}
	if (((geometry->partition_first_lba %
	    GTA4L_LOG_SECTORS_PER_BLOCK) != 0u) ||
	    ((geometry->root_image_bytes % GTA4L_LOG_BLOCK_BYTES) != 0u)) {
		return gta4l_log_fail(reason, GTA4L_LOG_ALIGNMENT);
	}
	if (geometry->partition_last_lba == UINT64_MAX) {
		return gta4l_log_fail(reason, GTA4L_LOG_OVERFLOW);
	}
	sectors = (geometry->partition_last_lba -
	    geometry->partition_first_lba) + 1u;
	usable = sectors / GTA4L_LOG_SECTORS_PER_BLOCK;
	if (usable == 0u) {
		return gta4l_log_fail(reason, GTA4L_LOG_SIZE);
	}
	if (((uint64_t)geometry->reserve_blocks > usable) ||
	    (window > (uint64_t)geometry->reserve_blocks) ||
	    (window > usable)) {
		return gta4l_log_fail(reason, GTA4L_LOG_SIZE);
	}
	root_blocks = geometry->root_image_bytes / GTA4L_LOG_BLOCK_BYTES;
	if (gta4l_log_add(root_blocks, geometry->guard_blocks, &needed) != 0) {
		return gta4l_log_fail(reason, GTA4L_LOG_OVERFLOW);
	}
	first_block = usable - window;
	if (first_block < needed) {
		return gta4l_log_fail(reason, GTA4L_LOG_GUARD);
	}
	if (gta4l_log_mul(first_block, GTA4L_LOG_SECTORS_PER_BLOCK,
	    &block_sectors) != 0) {
		return gta4l_log_fail(reason, GTA4L_LOG_OVERFLOW);
	}
	if (gta4l_log_add(geometry->partition_first_lba, block_sectors,
	    &first_lba) != 0) {
		return gta4l_log_fail(reason, GTA4L_LOG_OVERFLOW);
	}
	if ((gta4l_log_mul(window, GTA4L_LOG_SECTORS_PER_BLOCK,
	    &block_sectors) != 0) || (block_sectors == 0u) ||
	    (gta4l_log_add(first_lba, block_sectors - 1u, &last_lba) != 0)) {
		return gta4l_log_fail(reason, GTA4L_LOG_OVERFLOW);
	}
	if (last_lba > geometry->partition_last_lba) {
		return gta4l_log_fail(reason, GTA4L_LOG_SIZE);
	}

	plan->usable_blocks = usable;
	plan->first_block = first_block;
	plan->window_blocks = window;
	plan->first_lba = first_lba;
	plan->last_lba = last_lba;
	return 1;
}

int
gta4l_log_sector(const struct gta4l_log_plan *plan, uint64_t lba,
    uint32_t sectors, uint32_t *reason)
{
	uint64_t last;

	if (reason != 0) {
		*reason = GTA4L_LOG_OK;
	}
	if ((plan == 0) || (sectors == 0u) ||
	    (plan->first_lba > plan->last_lba)) {
		return gta4l_log_fail(reason, GTA4L_LOG_BAD_ARGUMENT);
	}
	if (lba < plan->first_lba) {
		return gta4l_log_fail(reason, GTA4L_LOG_OUT_OF_RANGE);
	}
	if (gta4l_log_add(lba, (uint64_t)sectors - 1u, &last) != 0) {
		return gta4l_log_fail(reason, GTA4L_LOG_OVERFLOW);
	}
	if (last > plan->last_lba) {
		return gta4l_log_fail(reason, GTA4L_LOG_OUT_OF_RANGE);
	}
	return 1;
}

int
gta4l_log_chunk_next(uint32_t capacity, uint32_t next_off, uint32_t bufx,
    uint32_t max_bytes, struct gta4l_log_chunk *chunk)
{
	uint32_t pending;
	uint32_t run;
	uint32_t bytes;

	if ((chunk == 0) || (capacity == 0u) || (max_bytes == 0u)) {
		return 0;
	}
	if ((next_off >= capacity) || (bufx >= capacity)) {
		return 0;
	}
	pending = (bufx >= next_off) ? (bufx - next_off) :
	    (capacity - next_off + bufx);
	if (pending == 0u) {
		return 0;
	}
	bytes = (pending < max_bytes) ? pending : max_bytes;
	run = capacity - next_off;
	if (bytes > run) {
		bytes = run;
	}
	chunk->offset = next_off;
	chunk->bytes = bytes;
	return 1;
}

uint32_t
gta4l_log_text_start(const uint8_t *buffer, uint32_t capacity,
    uint32_t bufx)
{
	uint32_t index;
	uint32_t steps;

	if ((buffer == 0) || (capacity == 0u) || (bufx >= capacity)) {
		return 0u;
	}
	/* The static msgbuf starts zeroed and never receives a NUL through
	 * log_putc, so the last zero before the write pointer borders the
	 * oldest retained message. A ring full of text has no zero, and the
	 * oldest byte is then the write pointer itself. */
	index = bufx;
	for (steps = 0u; steps < capacity; steps++) {
		index = (index == 0u) ? (capacity - 1u) : (index - 1u);
		if (buffer[index] == 0u) {
			index++;
			return (index == capacity) ? 0u : index;
		}
	}
	return bufx;
}

uint32_t
gta4l_log_crc32(const uint8_t *data, uint32_t bytes)
{
	uint32_t crc = 0xFFFFFFFFu;
	uint32_t index;
	uint32_t bit;

	if (data == 0) {
		return 0u;
	}
	for (index = 0u; index < bytes; index++) {
		crc ^= data[index];
		for (bit = 0u; bit < 8u; bit++) {
			crc = (crc >> 1) ^
			    (0xEDB88320u & (0u - (crc & 1u)));
		}
	}
	return ~crc;
}

static void
gta4l_log_put16(uint8_t *p, uint16_t value)
{
	p[0] = (uint8_t)value;
	p[1] = (uint8_t)(value >> 8);
}

static void
gta4l_log_put32(uint8_t *p, uint32_t value)
{
	unsigned index;

	for (index = 0u; index < 4u; index++) {
		p[index] = (uint8_t)(value >> (8u * index));
	}
}

static void
gta4l_log_put64(uint8_t *p, uint64_t value)
{
	unsigned index;

	for (index = 0u; index < 8u; index++) {
		p[index] = (uint8_t)(value >> (8u * index));
	}
}

static uint16_t
gta4l_log_get16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t
gta4l_log_get32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t
gta4l_log_get64(const uint8_t *p)
{
	return (uint64_t)gta4l_log_get32(p) |
	    ((uint64_t)gta4l_log_get32(p + 4) << 32);
}

uint32_t
gta4l_log_header_encode(const struct gta4l_log_header *header,
    uint8_t *block)
{
	if ((header == 0) || (block == 0) || (header->generation == 0u) ||
	    (header->window_blocks != GTA4L_LOG_WINDOW_BLOCKS) ||
	    (header->data_blocks != GTA4L_LOG_DATA_BLOCKS)) {
		return 0xFFFFFFFFu;
	}
	gta4l_log_zero(block, GTA4L_LOG_BLOCK_BYTES);
	gta4l_log_put32(block, GTA4L_LOG_HEADER_MAGIC);
	gta4l_log_put16(block + 4, (uint16_t)GTA4L_LOG_VERSION);
	gta4l_log_put16(block + 6, (uint16_t)GTA4L_LOG_HEADER_BYTES);
	gta4l_log_put32(block + GTA4L_LOG_HEADER_SLOT_GENERATION,
	    header->generation);
	gta4l_log_put32(block + GTA4L_LOG_HEADER_SLOT_SEQ, header->seq);
	gta4l_log_put64(block + GTA4L_LOG_HEADER_SLOT_FIRST_LBA,
	    header->first_lba);
	gta4l_log_put32(block + GTA4L_LOG_HEADER_SLOT_WINDOW_BLOCKS,
	    header->window_blocks);
	gta4l_log_put32(block + GTA4L_LOG_HEADER_SLOT_DATA_BLOCKS,
	    header->data_blocks);
	gta4l_log_put32(block + GTA4L_LOG_HEADER_SLOT_BLOCK_BYTES,
	    GTA4L_LOG_BLOCK_BYTES);
	gta4l_log_put32(block + GTA4L_LOG_HEADER_SLOT_PAYLOAD_BYTES,
	    GTA4L_LOG_PAYLOAD_BYTES);
	gta4l_log_put32(block + GTA4L_LOG_HEADER_CRC_OFF,
	    gta4l_log_crc32(block, GTA4L_LOG_HEADER_CRC_BYTES));
	return header->generation % GTA4L_LOG_HEADER_BLOCKS;
}

int
gta4l_log_header_decode(const uint8_t *block,
    struct gta4l_log_header *header)
{
	if ((block == 0) || (header == 0)) {
		return 0;
	}
	if ((gta4l_log_get32(block) != GTA4L_LOG_HEADER_MAGIC) ||
	    (gta4l_log_get16(block + 4) != GTA4L_LOG_VERSION) ||
	    (gta4l_log_get16(block + 6) != GTA4L_LOG_HEADER_BYTES) ||
	    (gta4l_log_get32(block + GTA4L_LOG_HEADER_SLOT_GENERATION) ==
	    0u) ||
	    (gta4l_log_get32(block + GTA4L_LOG_HEADER_SLOT_WINDOW_BLOCKS) !=
	    GTA4L_LOG_WINDOW_BLOCKS) ||
	    (gta4l_log_get32(block + GTA4L_LOG_HEADER_SLOT_DATA_BLOCKS) !=
	    GTA4L_LOG_DATA_BLOCKS) ||
	    (gta4l_log_get32(block + GTA4L_LOG_HEADER_SLOT_BLOCK_BYTES) !=
	    GTA4L_LOG_BLOCK_BYTES) ||
	    (gta4l_log_get32(block + GTA4L_LOG_HEADER_SLOT_PAYLOAD_BYTES) !=
	    GTA4L_LOG_PAYLOAD_BYTES) ||
	    (gta4l_log_get32(block + GTA4L_LOG_HEADER_CRC_OFF) !=
	    gta4l_log_crc32(block, GTA4L_LOG_HEADER_CRC_BYTES))) {
		return 0;
	}
	header->generation =
	    gta4l_log_get32(block + GTA4L_LOG_HEADER_SLOT_GENERATION);
	header->seq = gta4l_log_get32(block + GTA4L_LOG_HEADER_SLOT_SEQ);
	header->first_lba =
	    gta4l_log_get64(block + GTA4L_LOG_HEADER_SLOT_FIRST_LBA);
	header->window_blocks = GTA4L_LOG_WINDOW_BLOCKS;
	header->data_blocks = GTA4L_LOG_DATA_BLOCKS;
	if ((header->first_lba % GTA4L_LOG_SECTORS_PER_BLOCK) != 0u) {
		return 0;
	}
	return 1;
}

int
gta4l_log_header_newest(const uint8_t *slot_a, const uint8_t *slot_b,
    struct gta4l_log_header *header, uint32_t *slot)
{
	struct gta4l_log_header a;
	struct gta4l_log_header b;
	int a_valid;
	int b_valid;

	if ((header == 0) || (slot == 0)) {
		return 0;
	}
	a_valid = gta4l_log_header_decode(slot_a, &a);
	b_valid = gta4l_log_header_decode(slot_b, &b);
	if (a_valid && b_valid) {
		/* Generation arithmetic is ignored: a wrap needs 2^32 boots
		 * and is out of scope. Equal generations keep slot a. */
		if (b.generation > a.generation) {
			*header = b;
			*slot = 1u;
		} else {
			*header = a;
			*slot = 0u;
		}
		return 1;
	}
	if (a_valid) {
		*header = a;
		*slot = 0u;
		return 1;
	}
	if (b_valid) {
		*header = b;
		*slot = 1u;
		return 1;
	}
	return 0;
}

int
gta4l_log_block_encode(const struct gta4l_log_block *block,
    const uint8_t *payload, uint8_t *out)
{
	if ((block == 0) || (out == 0) || (block->generation == 0u)) {
		return 0;
	}
	if ((block->bytes > GTA4L_LOG_PAYLOAD_BYTES) ||
	    ((block->bytes != 0u) && (payload == 0))) {
		return 0;
	}
	gta4l_log_zero(out, GTA4L_LOG_BLOCK_BYTES);
	gta4l_log_put32(out, GTA4L_LOG_BLOCK_MAGIC);
	gta4l_log_put16(out + 4, (uint16_t)GTA4L_LOG_VERSION);
	gta4l_log_put16(out + 6, (uint16_t)GTA4L_LOG_BLOCK_HEADER_BYTES);
	gta4l_log_put32(out + GTA4L_LOG_BLOCK_SLOT_GENERATION,
	    block->generation);
	gta4l_log_put32(out + GTA4L_LOG_BLOCK_SLOT_SEQ, block->seq);
	gta4l_log_put32(out + GTA4L_LOG_BLOCK_SLOT_MSGBUF_OFFSET,
	    block->msgbuf_offset);
	gta4l_log_put16(out + GTA4L_LOG_BLOCK_SLOT_BYTES, block->bytes);
	gta4l_log_put16(out + GTA4L_LOG_BLOCK_SLOT_FLAGS, block->flags);
	if (block->bytes != 0u) {
		memcpy(out + GTA4L_LOG_BLOCK_HEADER_BYTES, payload,
		    block->bytes);
	}
	gta4l_log_put32(out + GTA4L_LOG_BLOCK_SLOT_CRC,
	    gta4l_log_crc32(out + GTA4L_LOG_BLOCK_HEADER_BYTES,
	    block->bytes));
	return 1;
}

int
gta4l_log_block_decode(const uint8_t *block,
    struct gta4l_log_block *out, const uint8_t **payload)
{
	uint16_t bytes;

	if ((block == 0) || (out == 0) || (payload == 0)) {
		return 0;
	}
	if ((gta4l_log_get32(block) != GTA4L_LOG_BLOCK_MAGIC) ||
	    (gta4l_log_get16(block + 4) != GTA4L_LOG_VERSION) ||
	    (gta4l_log_get16(block + 6) != GTA4L_LOG_BLOCK_HEADER_BYTES) ||
	    (gta4l_log_get32(block + GTA4L_LOG_BLOCK_SLOT_GENERATION) ==
	    0u)) {
		return 0;
	}
	bytes = gta4l_log_get16(block + GTA4L_LOG_BLOCK_SLOT_BYTES);
	if (bytes > GTA4L_LOG_PAYLOAD_BYTES) {
		return 0;
	}
	if (gta4l_log_get32(block + GTA4L_LOG_BLOCK_SLOT_CRC) !=
	    gta4l_log_crc32(block + GTA4L_LOG_BLOCK_HEADER_BYTES, bytes)) {
		return 0;
	}
	out->generation =
	    gta4l_log_get32(block + GTA4L_LOG_BLOCK_SLOT_GENERATION);
	out->seq = gta4l_log_get32(block + GTA4L_LOG_BLOCK_SLOT_SEQ);
	out->msgbuf_offset = gta4l_log_get32(block +
	    GTA4L_LOG_BLOCK_SLOT_MSGBUF_OFFSET);
	out->bytes = bytes;
	out->flags = gta4l_log_get16(block + GTA4L_LOG_BLOCK_SLOT_FLAGS);
	*payload = block + GTA4L_LOG_BLOCK_HEADER_BYTES;
	return 1;
}

uint32_t
gta4l_log_block_slot(uint32_t seq)
{
	return GTA4L_LOG_HEADER_BLOCKS +
	    (seq % GTA4L_LOG_DATA_BLOCKS);
}

const char *
gta4l_log_reason_string(uint32_t reason)
{
	switch (reason) {
	case GTA4L_LOG_OK:
		return "ok";
	case GTA4L_LOG_BAD_ARGUMENT:
		return "bad argument";
	case GTA4L_LOG_GEOMETRY:
		return "geometry";
	case GTA4L_LOG_ALIGNMENT:
		return "alignment";
	case GTA4L_LOG_OVERFLOW:
		return "overflow";
	case GTA4L_LOG_SIZE:
		return "size";
	case GTA4L_LOG_GUARD:
		return "guard";
	case GTA4L_LOG_OUT_OF_RANGE:
		return "out of range";
	case GTA4L_LOG_MEDIA:
		return "media";
	default:
		return "unknown";
	}
}
