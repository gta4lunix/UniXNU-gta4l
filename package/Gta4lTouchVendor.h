// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Read a touch-firmware file out of the tablet's own Android vendor
// partition, at boot, without redistributing it.
//
// The chain is: GPT finds `super`; the Android dynamic-partition metadata at
// super + 12,288 maps `vendor` to one or more linear extents inside super; a
// minimal read-only ext4 walk finds /firmware/<name>. Everything here is
// bounded by the GPT geometry the caller supplies and by the sizes in the
// metadata. The caller still checks the bytes against the pinned SHA-256
// list.
//
// This file performs no I/O of its own: the caller supplies 512-byte sector
// reads, so the parser can be host-tested against an image in a file.

#ifndef GTA4L_TOUCH_VENDOR_H
#define GTA4L_TOUCH_VENDOR_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GTA4L_TOUCH_VENDOR_SECTOR_BYTES 512u
#define GTA4L_TOUCH_VENDOR_BLOCK_BYTES 4096u
#define GTA4L_TOUCH_VENDOR_LP_OFFSET 12288u
#define GTA4L_TOUCH_VENDOR_LP_MAGIC 0x414c5030u /* "PLA\0" */
#define GTA4L_TOUCH_VENDOR_LP_HEADER_MIN 128u
#define GTA4L_TOUCH_VENDOR_LP_HEADER_MAX 256u
#define GTA4L_TOUCH_VENDOR_LP_TABLES_SIZE_OFF 44u
#define GTA4L_TOUCH_VENDOR_LP_DESCRIPTORS 80u
#define GTA4L_TOUCH_VENDOR_LP_PART_ENTRY 52u
#define GTA4L_TOUCH_VENDOR_LP_EXTENT_ENTRY 24u
#define GTA4L_TOUCH_VENDOR_MAX_RUNS 4u
#define GTA4L_TOUCH_VENDOR_EXT4_SUPER_OFF 1024u
#define GTA4L_TOUCH_VENDOR_EXT4_MAGIC 0xef53u
#define GTA4L_TOUCH_VENDOR_EXT4_EXTENT_MAGIC 0xf30au
#define GTA4L_TOUCH_VENDOR_EXT4_ROOT_INODE 2u
#define GTA4L_TOUCH_VENDOR_EXT4_INODE_KEEP 128u
#define GTA4L_TOUCH_VENDOR_EXT4_INODE_MAX 256u
#define GTA4L_TOUCH_VENDOR_EXT4_MAX_FILE_BYTES (256u * 1024u)
#define GTA4L_TOUCH_VENDOR_EXT4_MAX_EXTENTS 16u
/* META_BG, INLINE_DATA and ENCRYPT change how inodes are found or read. */
#define GTA4L_TOUCH_VENDOR_EXT4_UNSUPPORTED \
	(0x10u | 0x8000u | 0x10000u)

enum gta4l_touch_vendor_result {
	GTA4L_TOUCH_VENDOR_OK = 0,
	GTA4L_TOUCH_VENDOR_BAD_ARGUMENT = 1,
	GTA4L_TOUCH_VENDOR_IO = 2,
	GTA4L_TOUCH_VENDOR_BAD_LP_MAGIC = 3,
	GTA4L_TOUCH_VENDOR_LP_BOUNDS = 4,
	GTA4L_TOUCH_VENDOR_LP_NO_VENDOR = 5,
	GTA4L_TOUCH_VENDOR_BAD_EXT4_MAGIC = 6,
	GTA4L_TOUCH_VENDOR_EXT4_INODE = 7,
	GTA4L_TOUCH_VENDOR_EXT4_DIR = 8,
	GTA4L_TOUCH_VENDOR_EXT4_FILE = 9,
	GTA4L_TOUCH_VENDOR_TOO_LARGE = 10,
	GTA4L_TOUCH_VENDOR_NOT_FOUND = 11,
	GTA4L_TOUCH_VENDOR_EXT4_FEATURES = 12
};

/* 512-byte sector read: returns 1 on success. `block` is a caller-owned
 * 4 KiB scratch buffer: the reader keeps no 4 KiB frame on the kernel stack. */
struct gta4l_touch_vendor_io {
	void *context;
	int (*read)(void *context, uint64_t first_sector, uint32_t sectors,
	    void *destination);
	uint8_t *block;
	uint32_t block_bytes;
};

struct gta4l_touch_vendor_extent {
	uint64_t first_sector;	/* absolute, in 512-byte sectors */
	uint64_t sectors;
};

struct gta4l_touch_vendor_map {
	struct gta4l_touch_vendor_extent runs[GTA4L_TOUCH_VENDOR_MAX_RUNS];
	uint32_t count;
	uint64_t sectors;	/* total logical size */
};

/* Parse the dynamic-partition metadata block and fill the map for `name`.
 * `super_first_sector` is the absolute GPT start; the metadata block starts
 * at GTA4L_TOUCH_VENDOR_LP_OFFSET inside it. */
int gta4l_touch_vendor_find_partition(const uint8_t *metadata,
    uint32_t bytes, uint64_t super_first_sector, uint64_t super_sectors,
    const char *name, struct gta4l_touch_vendor_map *map, uint32_t *reason);

/* Read /firmware/<name> into `destination`. Returns 1 and the byte count, or
 * 0 and a reason. Files need not be a multiple of the block size. */
int gta4l_touch_vendor_read_file(const struct gta4l_touch_vendor_io *io,
    const struct gta4l_touch_vendor_map *map, const char *name,
    uint8_t *destination, uint32_t capacity, uint32_t *bytes,
    uint32_t *reason);

/* Stable text for diagnostics and tests. Never returns NULL. */
const char *gta4l_touch_vendor_reason_string(uint32_t reason);

#ifdef __cplusplus
}
#endif

#endif /* GTA4L_TOUCH_VENDOR_H */
