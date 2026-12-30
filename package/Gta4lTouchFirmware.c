// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Portable gta4l touch-firmware container: geometry, parser and the pinned
// hash list. No I/O; Gta4lEmmcBlock.cpp reads the window and Gta4lTouchFirmware
// decides whether what it read is a container this build accepts.

#include "Gta4lTouchFirmware.h"

#include <string.h>

struct gta4l_touch_fw_pin {
	const char *name;
	uint8_t sha256[32];
};

/* SHA-256 of the blobs validated in out/gta4l/firmware-novatek and
 * out/gta4l/firmware-hx83102e. The list identifies firmware we have run; it
 * does not contain any of it. A panel whose blob is not listed here uses the
 * embedded image of a development build instead. */
static const struct gta4l_touch_fw_pin gta4l_touch_fw_pins[] = {
	{ "novatek_ts_fw_hlt_auo.bin",
	  { 0x23, 0xda, 0x08, 0x5b, 0xa3, 0x41, 0xba, 0xfa, 0x58, 0xbf, 0x29,
	    0x10, 0x11, 0xf1, 0x09, 0xd2, 0xc5, 0x66, 0xd8, 0x86, 0x6f, 0xd5,
	    0x20, 0xa8, 0x35, 0x14, 0x80, 0xf6, 0x59, 0xc0, 0x35, 0x7b } },
	{ "novatek_ts_fw_lce_panda.bin",
	  { 0x14, 0xd6, 0x69, 0xdc, 0x65, 0x76, 0x68, 0x57, 0xbc, 0x39, 0x13,
	    0xf9, 0x38, 0xd3, 0xc5, 0x3c, 0x36, 0x42, 0x8f, 0x09, 0x84, 0xe0,
	    0x76, 0xce, 0xab, 0xe6, 0xcc, 0xdf, 0xba, 0x97, 0xc3, 0x6e } },
	{ "novatek_ts_fw_lide_hsd.bin",
	  { 0x1b, 0x0d, 0x39, 0xee, 0x7b, 0x2c, 0x0a, 0x60, 0x0e, 0x49, 0x62,
	    0x4c, 0x47, 0x10, 0xc4, 0xd1, 0x11, 0xd8, 0xc4, 0x0a, 0x52, 0x0a,
	    0x94, 0x25, 0x5f, 0xf6, 0xd3, 0x0f, 0xe6, 0x7c, 0x7c, 0x7e } },
	{ "novatek_ts_fw_txd_inx.bin",
	  { 0x8a, 0xad, 0x53, 0xca, 0x0c, 0x99, 0x2f, 0x81, 0xac, 0x34, 0x5b,
	    0xf3, 0xc5, 0x2b, 0xde, 0x2e, 0x26, 0x5b, 0xcf, 0x4b, 0x74, 0x45,
	    0x8c, 0xf7, 0xcc, 0x30, 0xd5, 0x4f, 0x64, 0xde, 0x77, 0xe7 } },
	{ "Himax_firmware_djn_jdi.bin",
	  { 0xbb, 0x4a, 0xe5, 0x97, 0x3d, 0x32, 0xdf, 0xff, 0xa2, 0x65, 0x06,
	    0xaa, 0xc0, 0xf4, 0x15, 0xe4, 0x57, 0xa4, 0xda, 0xa3, 0xa2, 0x1e,
	    0xb4, 0x9d, 0xa7, 0xf6, 0x33, 0x9e, 0x99, 0x75, 0xd2, 0x86 } },
	{ "Himax_firmware_hlt_auo.bin",
	  { 0x77, 0x62, 0x81, 0x73, 0xf4, 0x25, 0x32, 0x82, 0xae, 0xc3, 0xb3,
	    0x08, 0x52, 0x28, 0x65, 0x43, 0x36, 0x38, 0x52, 0x79, 0x8e, 0x19,
	    0xdf, 0x6f, 0xbc, 0x74, 0x09, 0xe5, 0xe0, 0x26, 0x66, 0x3f } },
	{ "Himax_firmware_inx_fhd.bin",
	  { 0xa2, 0xc9, 0xfd, 0x84, 0x9a, 0x2e, 0xa7, 0x95, 0x12, 0x56, 0x80,
	    0xa3, 0x73, 0x3b, 0xf5, 0x9c, 0x52, 0xce, 0xd5, 0xb3, 0x70, 0xfc,
	    0x0c, 0x00, 0xe0, 0x17, 0x98, 0x05, 0x9b, 0x1b, 0xac, 0xbb } },
	{ "Himax_firmware_lide_hsd.bin",
	  { 0x6e, 0xeb, 0x8c, 0x06, 0xee, 0x2d, 0xd0, 0xda, 0xe6, 0x38, 0xd9,
	    0x97, 0xbc, 0xa4, 0x97, 0xcc, 0x54, 0x9e, 0x91, 0x8b, 0x60, 0x3e,
	    0x82, 0x40, 0xb8, 0x44, 0x28, 0x31, 0x42, 0x65, 0x74, 0x37 } },
	{ "Himax_firmware_tianma_tianma.bin",
	  { 0xee, 0xe8, 0x1e, 0xb8, 0x01, 0x77, 0x61, 0x33, 0x06, 0xe5, 0x69,
	    0x19, 0x5f, 0x37, 0x72, 0x70, 0x01, 0x5f, 0xac, 0xf4, 0xb8, 0x9e,
	    0x7e, 0x3c, 0x16, 0xab, 0x40, 0x21, 0x67, 0xa3, 0xe9, 0xcf } },
	{ "Himax_firmware_txd_auo.bin",
	  { 0x70, 0x21, 0x31, 0x29, 0xc0, 0xd8, 0xa5, 0xbf, 0x6a, 0xf2, 0x32,
	    0xbe, 0x49, 0x8e, 0xca, 0x95, 0x71, 0xf2, 0x45, 0x2f, 0xcd, 0x75,
	    0x5b, 0xfb, 0xd1, 0xaa, 0x29, 0xb0, 0x55, 0x3c, 0x6c, 0xbd } },
	{ "Himax_firmware_txd_auo_al.bin",
	  { 0x84, 0xb5, 0x0c, 0x76, 0x9a, 0x09, 0x15, 0x19, 0xbb, 0x29, 0x76,
	    0xfe, 0xa8, 0xba, 0x3f, 0x7d, 0xc9, 0xd1, 0xe8, 0x06, 0x7f, 0xe5,
	    0xcd, 0xbe, 0x2c, 0x8a, 0x53, 0xf9, 0xf2, 0x27, 0xb6, 0xb7 } },
	{ "Himax_firmware_txd_inx.bin",
	  { 0xb2, 0xc4, 0xd2, 0x1a, 0x5a, 0xc2, 0x61, 0xa8, 0xe0, 0xa1, 0x74,
	    0x54, 0xf4, 0xd8, 0x0c, 0xcc, 0x0a, 0x34, 0x56, 0xaf, 0x14, 0x3f,
	    0xf2, 0x57, 0x41, 0xbc, 0xb3, 0x46, 0x9b, 0x7d, 0x65, 0x40 } },
};

#define GTA4L_TOUCH_FW_PIN_COUNT \
	(sizeof(gta4l_touch_fw_pins) / sizeof(gta4l_touch_fw_pins[0]))

static uint32_t
gta4l_touch_fw_get32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t
gta4l_touch_fw_crc32(const uint8_t *data, uint32_t bytes)
{
	uint32_t crc = 0xffffffffu;
	uint32_t at;
	uint32_t bit;

	for (at = 0u; at < bytes; at++) {
		crc ^= data[at];
		for (bit = 0u; bit < 8u; bit++) {
			crc = (crc >> 1) ^
			    (0xedb88320u & (0u - (crc & 1u)));
		}
	}
	return ~crc;
}

static int
gta4l_touch_fw_fail(uint32_t *reason, uint32_t value)
{
	if (reason != 0) {
		*reason = value;
	}
	return 0;
}

int
gta4l_touch_fw_plan_build(const struct gta4l_touch_fw_geometry *geometry,
    struct gta4l_touch_fw_plan *plan, uint32_t *reason)
{
	uint64_t sectors;
	uint64_t usable;
	uint64_t first_block;
	uint64_t first_lba;
	uint64_t block_sectors;
	uint64_t last_lba;
	const uint64_t window = GTA4L_TOUCH_FW_WINDOW_BLOCKS;

	if (reason != 0) {
		*reason = GTA4L_TOUCH_FW_OK;
	}
	if ((geometry == 0) || (plan == 0)) {
		return gta4l_touch_fw_fail(reason,
		    GTA4L_TOUCH_FW_BAD_ARGUMENT);
	}
	memset(plan, 0, sizeof(*plan));
	if ((geometry->partition_first_lba >= geometry->partition_last_lba) ||
	    (geometry->reserve_blocks < window)) {
		return gta4l_touch_fw_fail(reason, GTA4L_TOUCH_FW_GEOMETRY);
	}
	if ((geometry->partition_first_lba %
	    GTA4L_TOUCH_FW_SECTORS_PER_BLOCK) != 0u) {
		return gta4l_touch_fw_fail(reason, GTA4L_TOUCH_FW_ALIGNMENT);
	}
	if (geometry->partition_last_lba == UINT64_MAX) {
		return gta4l_touch_fw_fail(reason, GTA4L_TOUCH_FW_OVERFLOW);
	}
	sectors = (geometry->partition_last_lba -
	    geometry->partition_first_lba) + 1u;
	usable = sectors / GTA4L_TOUCH_FW_SECTORS_PER_BLOCK;
	if ((usable < window) ||
	    ((uint64_t)geometry->reserve_blocks > usable)) {
		return gta4l_touch_fw_fail(reason, GTA4L_TOUCH_FW_SIZE);
	}
	/* First block of the reserve; the store ends just below it. */
	first_block = usable - geometry->reserve_blocks;
	block_sectors = first_block * GTA4L_TOUCH_FW_SECTORS_PER_BLOCK;
	first_lba = geometry->partition_first_lba + block_sectors;
	last_lba = first_lba + window * GTA4L_TOUCH_FW_SECTORS_PER_BLOCK - 1u;
	if (last_lba > geometry->partition_last_lba) {
		return gta4l_touch_fw_fail(reason, GTA4L_TOUCH_FW_SIZE);
	}

	plan->usable_blocks = usable;
	plan->first_block = first_block;
	plan->window_blocks = window;
	plan->first_lba = first_lba;
	plan->last_lba = last_lba;
	return 1;
}

int
gta4l_touch_fw_header_parse(const uint8_t *block, uint32_t bytes,
    struct gta4l_touch_fw_header *header, uint32_t *reason)
{
	uint32_t entries;
	uint32_t used;
	uint32_t window;
	uint32_t at;
	uint32_t end;
	char panel[GTA4L_TOUCH_FW_PANEL_BYTES];

	if (reason != 0) {
		*reason = GTA4L_TOUCH_FW_OK;
	}
	if ((block == 0) || (header == 0) ||
	    (bytes < GTA4L_TOUCH_FW_HEADER_BYTES)) {
		return gta4l_touch_fw_fail(reason,
		    GTA4L_TOUCH_FW_BAD_ARGUMENT);
	}
	if ((gta4l_touch_fw_get32(block + GTA4L_TOUCH_FW_HEADER_SLOT_MAGIC) !=
	    GTA4L_TOUCH_FW_MAGIC) ||
	    (gta4l_touch_fw_get32(block + GTA4L_TOUCH_FW_HEADER_SLOT_VERSION) !=
	    GTA4L_TOUCH_FW_VERSION)) {
		return gta4l_touch_fw_fail(reason, GTA4L_TOUCH_FW_BAD_MAGIC);
	}
	if (bytes < GTA4L_TOUCH_FW_BLOCK_BYTES) {
		return gta4l_touch_fw_fail(reason, GTA4L_TOUCH_FW_BOUNDS);
	}
	if ((gta4l_touch_fw_get32(block + GTA4L_TOUCH_FW_HEADER_SLOT_BYTES) !=
	    GTA4L_TOUCH_FW_HEADER_BYTES) ||
	    (gta4l_touch_fw_get32(block + GTA4L_TOUCH_FW_HEADER_CRC_OFF) !=
	    gta4l_touch_fw_crc32(block, GTA4L_TOUCH_FW_HEADER_CRC_BYTES))) {
		return gta4l_touch_fw_fail(reason, GTA4L_TOUCH_FW_CRC);
	}
	entries = gta4l_touch_fw_get32(block +
	    GTA4L_TOUCH_FW_HEADER_SLOT_ENTRIES);
	used = gta4l_touch_fw_get32(block + GTA4L_TOUCH_FW_HEADER_SLOT_USED);
	if ((entries == 0u) || (entries > GTA4L_TOUCH_FW_MAX_ENTRIES)) {
		return gta4l_touch_fw_fail(reason, GTA4L_TOUCH_FW_BOUNDS);
	}
	end = GTA4L_TOUCH_FW_ENTRIES_OFF + entries *
	    GTA4L_TOUCH_FW_ENTRY_BYTES;
	if ((end > bytes) || (used < GTA4L_TOUCH_FW_BLOCK_BYTES) ||
	    (used > GTA4L_TOUCH_FW_WINDOW_BYTES)) {
		return gta4l_touch_fw_fail(reason, GTA4L_TOUCH_FW_BOUNDS);
	}
	/* The panel slot is PANEL_BYTES long and is not required to fill it;
	 * copy at most that many bytes and always terminate. */
	for (at = 0u; at < GTA4L_TOUCH_FW_PANEL_BYTES - 1u; at++) {
		panel[at] = (char)block[GTA4L_TOUCH_FW_HEADER_SLOT_PANEL + at];
		if (panel[at] == '\0') {
			break;
		}
	}
	panel[at] = '\0';
	for (at = 0u; at < GTA4L_TOUCH_FW_PANEL_BYTES; at++) {
		header->panel[at] = panel[at];
		if (panel[at] == '\0') {
			break;
		}
	}
	header->panel[GTA4L_TOUCH_FW_PANEL_BYTES - 1u] = '\0';
	if (header->panel[0] == '\0') {
		return gta4l_touch_fw_fail(reason, GTA4L_TOUCH_FW_NAME);
	}
	window = gta4l_touch_fw_get32(block +
	    GTA4L_TOUCH_FW_HEADER_SLOT_WINDOW);
	if (window != GTA4L_TOUCH_FW_WINDOW_BLOCKS ||
	    (used % GTA4L_TOUCH_FW_BLOCK_BYTES) != 0u) {
		return gta4l_touch_fw_fail(reason, GTA4L_TOUCH_FW_SIZE);
	}
	header->entries = entries;
	header->used_bytes = used;
	return 1;
}

int
gta4l_touch_fw_entry_get(const uint8_t *block, uint32_t bytes,
    uint32_t index, struct gta4l_touch_fw_entry *entry, uint32_t *reason)
{
	const uint8_t *slot;
	uint32_t entries;
	uint32_t offset;
	uint32_t length;
	uint32_t at;

	if (reason != 0) {
		*reason = GTA4L_TOUCH_FW_OK;
	}
	if ((block == 0) || (entry == 0) ||
	    (bytes < GTA4L_TOUCH_FW_ENTRIES_OFF)) {
		return gta4l_touch_fw_fail(reason,
		    GTA4L_TOUCH_FW_BAD_ARGUMENT);
	}
	entries = gta4l_touch_fw_get32(block +
	    GTA4L_TOUCH_FW_HEADER_SLOT_ENTRIES);
	if ((entries == 0u) || (entries > GTA4L_TOUCH_FW_MAX_ENTRIES) ||
	    (index >= entries) ||
	    (GTA4L_TOUCH_FW_ENTRIES_OFF + entries *
	    GTA4L_TOUCH_FW_ENTRY_BYTES > bytes)) {
		return gta4l_touch_fw_fail(reason, GTA4L_TOUCH_FW_BOUNDS);
	}
	slot = block + GTA4L_TOUCH_FW_ENTRIES_OFF +
	    index * GTA4L_TOUCH_FW_ENTRY_BYTES;
	for (at = 0u; at < GTA4L_TOUCH_FW_NAME_BYTES; at++) {
		entry->name[at] = (char)slot[
		    GTA4L_TOUCH_FW_ENTRY_SLOT_NAME + at];
	}
	entry->name[GTA4L_TOUCH_FW_NAME_BYTES - 1u] = '\0';
	if (entry->name[0] == '\0') {
		return gta4l_touch_fw_fail(reason, GTA4L_TOUCH_FW_NAME);
	}
	offset = gta4l_touch_fw_get32(slot +
	    GTA4L_TOUCH_FW_ENTRY_SLOT_OFFSET);
	length = gta4l_touch_fw_get32(slot +
	    GTA4L_TOUCH_FW_ENTRY_SLOT_BYTES);
	if ((length == 0u) || (length > GTA4L_TOUCH_FW_MAX_BLOB_BYTES) ||
	    ((length % GTA4L_TOUCH_FW_BLOCK_BYTES) != 0u) ||
	    ((offset % GTA4L_TOUCH_FW_BLOCK_BYTES) != 0u) ||
	    (offset < GTA4L_TOUCH_FW_BLOCK_BYTES) ||
	    (offset > GTA4L_TOUCH_FW_WINDOW_BYTES) ||
	    (length > GTA4L_TOUCH_FW_WINDOW_BYTES - offset)) {
		return gta4l_touch_fw_fail(reason, GTA4L_TOUCH_FW_BOUNDS);
	}
	entry->offset = offset;
	entry->bytes = length;
	memcpy(entry->sha256, slot + GTA4L_TOUCH_FW_ENTRY_SLOT_SHA256,
	    sizeof(entry->sha256));
	return 1;
}

int
gta4l_touch_fw_find(const uint8_t *block, uint32_t bytes,
    const char *name, struct gta4l_touch_fw_entry *entry, uint32_t *reason)
{
	struct gta4l_touch_fw_entry candidate;
	uint32_t entries;
	uint32_t at;
	uint32_t ignored = GTA4L_TOUCH_FW_OK;

	if (reason != 0) {
		*reason = GTA4L_TOUCH_FW_OK;
	}
	if ((block == 0) || (name == 0) || (entry == 0) ||
	    (name[0] == '\0') || (strlen(name) >=
	    GTA4L_TOUCH_FW_NAME_BYTES)) {
		return gta4l_touch_fw_fail(reason,
		    GTA4L_TOUCH_FW_BAD_ARGUMENT);
	}
	entries = gta4l_touch_fw_get32(block +
	    GTA4L_TOUCH_FW_HEADER_SLOT_ENTRIES);
	if ((entries == 0u) || (entries > GTA4L_TOUCH_FW_MAX_ENTRIES)) {
		return gta4l_touch_fw_fail(reason, GTA4L_TOUCH_FW_BOUNDS);
	}
	for (at = 0u; at < entries; at++) {
		if (gta4l_touch_fw_entry_get(block, bytes, at, &candidate,
		    &ignored) == 0) {
			continue;
		}
		if (strcmp(candidate.name, name) != 0) {
			continue;
		}
		*entry = candidate;
		return 1;
	}
	return gta4l_touch_fw_fail(reason, GTA4L_TOUCH_FW_NOT_FOUND);
}

int
gta4l_touch_fw_hash_pinned(const char *name, const uint8_t sha256[32])
{
	uint32_t at;

	if ((name == 0) || (sha256 == 0)) {
		return 0;
	}
	for (at = 0u; at < GTA4L_TOUCH_FW_PIN_COUNT; at++) {
		if (strcmp(gta4l_touch_fw_pins[at].name, name) != 0) {
			continue;
		}
		return memcmp(gta4l_touch_fw_pins[at].sha256, sha256,
		    sizeof(gta4l_touch_fw_pins[at].sha256)) == 0 ? 1 : 0;
	}
	return 0;
}

const char *
gta4l_touch_fw_reason_string(uint32_t reason)
{
	switch (reason) {
	case GTA4L_TOUCH_FW_OK:
		return "ok";
	case GTA4L_TOUCH_FW_BAD_ARGUMENT:
		return "argument";
	case GTA4L_TOUCH_FW_GEOMETRY:
		return "geometry";
	case GTA4L_TOUCH_FW_ALIGNMENT:
		return "alignment";
	case GTA4L_TOUCH_FW_OVERFLOW:
		return "overflow";
	case GTA4L_TOUCH_FW_SIZE:
		return "size";
	case GTA4L_TOUCH_FW_BAD_MAGIC:
		return "bad magic";
	case GTA4L_TOUCH_FW_CRC:
		return "container crc";
	case GTA4L_TOUCH_FW_BOUNDS:
		return "container bounds";
	case GTA4L_TOUCH_FW_NAME:
		return "entry name";
	case GTA4L_TOUCH_FW_NOT_FOUND:
		return "blob missing";
	case GTA4L_TOUCH_FW_UNPINNED:
		return "blob unpinned";
	case GTA4L_TOUCH_FW_HASH:
		return "blob hash";
	default:
		return "unknown";
	}
}
