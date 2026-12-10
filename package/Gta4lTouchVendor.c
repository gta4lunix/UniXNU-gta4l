// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Read-only walk from the Android dynamic-partition metadata to a file in
// /firmware on the vendor filesystem. See Gta4lTouchVendor.h.

#include "Gta4lTouchVendor.h"

#include <string.h>

struct vendor_ext4 {
	struct gta4l_touch_vendor_io io;
	struct gta4l_touch_vendor_map map;
	uint8_t *block;
	uint32_t block_size;
	uint32_t sectors_per_block;
	uint32_t inode_size;
	uint32_t inodes_count;
	uint32_t inodes_per_group;
	uint32_t first_data_block;
	uint32_t desc_size;
};

struct extent_run {
	uint64_t logical;
	uint64_t physical;
	uint64_t blocks;
};

static uint16_t
vget16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t
vget32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t
vget64(const uint8_t *p)
{
	return (uint64_t)vget32(p) | ((uint64_t)vget32(p + 4) << 32);
}

static int
vfail(uint32_t *reason, uint32_t value)
{
	if (reason != 0) {
		*reason = value;
	}
	return 0;
}

/* Translate a vendor-relative sector to an absolute one. The map can hold up
 * to four linear runs, so `vendor` is not assumed contiguous. */
static int
vabsolute(const struct vendor_ext4 *fs, uint64_t sector, uint32_t sectors,
    uint64_t *absolute)
{
	uint32_t index;
	uint64_t at = 0u;

	if ((sectors == 0u) || (sector > fs->map.sectors) ||
	    (sectors > fs->map.sectors - sector)) {
		return 0;
	}
	for (index = 0u; index < fs->map.count; index++) {
		uint64_t run = fs->map.runs[index].sectors;

		if (sector < at + run) {
			if (sectors > at + run - sector) {
				return 0;	/* crosses a run: not mapped */
			}
			*absolute = fs->map.runs[index].first_sector +
			    (sector - at);
			return 1;
		}
		at += run;
	}
	return 0;
}

static int
vread(const struct vendor_ext4 *fs, uint64_t sector, uint32_t sectors,
    void *destination)
{
	uint64_t absolute;

	if ((fs->io.read == 0) || (sectors == 0u) ||
	    !vabsolute(fs, sector, sectors, &absolute) ||
	    (fs->io.read(fs->io.context, absolute, sectors, destination) == 0)) {
		return 0;
	}
	return 1;
}

static int
vread_block(const struct vendor_ext4 *fs, uint64_t block, void *destination)
{
	if (block > (UINT64_MAX / fs->sectors_per_block)) {
		return 0;
	}
	return vread(fs, block * fs->sectors_per_block, fs->sectors_per_block,
	    destination);
}

int
gta4l_touch_vendor_find_partition(const uint8_t *metadata, uint32_t bytes,
    uint64_t super_first_sector, uint64_t super_sectors, const char *name,
    struct gta4l_touch_vendor_map *map, uint32_t *reason)
{
	uint32_t header;
	uint32_t tables;
	uint32_t part_off, part_num, part_size;
	uint32_t extent_off, extent_num, extent_size;
	uint32_t index;

	if (reason != 0) {
		*reason = GTA4L_TOUCH_VENDOR_OK;
	}
	if ((metadata == 0) || (name == 0) || (map == 0) ||
	    (bytes < GTA4L_TOUCH_VENDOR_LP_HEADER_MIN)) {
		return vfail(reason, GTA4L_TOUCH_VENDOR_BAD_ARGUMENT);
	}
	memset(map, 0, sizeof(*map));
	if ((vget32(metadata) != GTA4L_TOUCH_VENDOR_LP_MAGIC) ||
	    (vget16(metadata + 4) != 10u)) {
		return vfail(reason, GTA4L_TOUCH_VENDOR_BAD_LP_MAGIC);
	}
	header = vget32(metadata + 8);
	if ((header != GTA4L_TOUCH_VENDOR_LP_HEADER_MIN) &&
	    (header != GTA4L_TOUCH_VENDOR_LP_HEADER_MAX)) {
		return vfail(reason, GTA4L_TOUCH_VENDOR_BAD_LP_MAGIC);
	}
	tables = vget32(metadata + GTA4L_TOUCH_VENDOR_LP_TABLES_SIZE_OFF);
	if ((tables == 0u) ||
	    (header > bytes) || (tables > bytes - header)) {
		return vfail(reason, GTA4L_TOUCH_VENDOR_LP_BOUNDS);
	}
	/* Descriptors are (offset, entries, size) relative to the tables. */
	part_off = vget32(metadata + GTA4L_TOUCH_VENDOR_LP_DESCRIPTORS);
	part_num = vget32(metadata + GTA4L_TOUCH_VENDOR_LP_DESCRIPTORS + 4);
	part_size = vget32(metadata + GTA4L_TOUCH_VENDOR_LP_DESCRIPTORS + 8);
	extent_off = vget32(metadata + GTA4L_TOUCH_VENDOR_LP_DESCRIPTORS + 12);
	extent_num = vget32(metadata + GTA4L_TOUCH_VENDOR_LP_DESCRIPTORS + 16);
	extent_size = vget32(metadata + GTA4L_TOUCH_VENDOR_LP_DESCRIPTORS + 20);
	if ((part_size != GTA4L_TOUCH_VENDOR_LP_PART_ENTRY) ||
	    (extent_size != GTA4L_TOUCH_VENDOR_LP_EXTENT_ENTRY) ||
	    (part_num == 0u) || (part_num > tables / part_size) ||
	    (part_off > tables) ||
	    (part_num * part_size > tables - part_off) ||
	    (extent_num == 0u) || (extent_num > tables / extent_size) ||
	    (extent_off > tables) ||
	    (extent_num * extent_size > tables - extent_off)) {
		return vfail(reason, GTA4L_TOUCH_VENDOR_LP_BOUNDS);
	}
	for (index = 0u; index < part_num; index++) {
		const uint8_t *part = metadata + header + part_off +
		    index * part_size;
		uint32_t first_extent = vget32(part + 40);
		uint32_t count = vget32(part + 44);
		uint32_t run;

		if (strncmp((const char *)part, name, 36) != 0) {
			continue;
		}
		if ((count == 0u) ||
		    (count > GTA4L_TOUCH_VENDOR_MAX_RUNS) ||
		    (first_extent >= extent_num) ||
		    (count > extent_num - first_extent)) {
			return vfail(reason, GTA4L_TOUCH_VENDOR_LP_BOUNDS);
		}
		for (run = 0u; run < count; run++) {
			const uint8_t *e = metadata + header + extent_off +
			    (first_extent + run) * extent_size;
			uint64_t sectors = vget64(e);
			uint32_t type = vget32(e + 8);
			uint64_t at = vget64(e + 12);
			uint32_t source = vget32(e + 20);

			/* Only a linear extent in this partition's area can be
			 * addressed by a 512-byte sector read; the start must
			 * be block aligned for the 4 KiB reader. */
			if ((type != 0u) || (source != 0u) || (sectors == 0u) ||
			    ((at % 8u) != 0u) || (at > super_sectors) ||
			    (sectors > super_sectors - at)) {
				return vfail(reason,
				    GTA4L_TOUCH_VENDOR_LP_BOUNDS);
			}
			map->runs[run].first_sector = super_first_sector + at;
			map->runs[run].sectors = sectors;
			map->sectors += sectors;
		}
		map->count = count;
		return 1;
	}
	return vfail(reason, GTA4L_TOUCH_VENDOR_LP_NO_VENDOR);
}

static int
vopen(struct vendor_ext4 *fs, const struct gta4l_touch_vendor_io *io,
    const struct gta4l_touch_vendor_map *map, uint32_t *reason)
{
	const uint8_t *sb;
	uint32_t log_block;
	uint32_t incompat;

	if ((io == 0) || (io->read == 0) || (map == 0) || (fs == 0) ||
	    (io->block == 0) ||
	    (io->block_bytes < GTA4L_TOUCH_VENDOR_BLOCK_BYTES) ||
	    (map->count == 0u) || (map->sectors == 0u)) {
		return vfail(reason, GTA4L_TOUCH_VENDOR_BAD_ARGUMENT);
	}
	memset(fs, 0, sizeof(*fs));
	fs->io = *io;
	fs->map = *map;
	fs->block = io->block;
	if (!vread(fs, 0u, 8u, fs->block)) {
		return vfail(reason, GTA4L_TOUCH_VENDOR_IO);
	}
	sb = fs->block + GTA4L_TOUCH_VENDOR_EXT4_SUPER_OFF;
	if (vget16(sb + 56u) != GTA4L_TOUCH_VENDOR_EXT4_MAGIC) {
		return vfail(reason, GTA4L_TOUCH_VENDOR_BAD_EXT4_MAGIC);
	}
	log_block = vget32(sb + 24u);
	if (log_block > 2u) {
		return vfail(reason, GTA4L_TOUCH_VENDOR_BAD_EXT4_MAGIC);
	}
	fs->block_size = 1024u << log_block;
	fs->sectors_per_block = fs->block_size / 512u;
	fs->inodes_count = vget32(sb);
	fs->first_data_block = vget32(sb + 20u);
	fs->inodes_per_group = vget32(sb + 40u);
	fs->inode_size = vget16(sb + 88u);
	if (fs->inode_size < 128u) {
		fs->inode_size = 128u;
	}
	incompat = vget32(sb + 96u);
	fs->desc_size = 32u;
	if (incompat & 0x80u) {
		uint32_t desc = vget16(sb + 254u);

		if ((desc >= 64u) && (desc <= fs->block_size)) {
			fs->desc_size = desc;
		}
	}
	if ((fs->block_size != 4096u) || (fs->inodes_per_group == 0u) ||
	    (fs->inodes_count == 0u) ||
	    (fs->inode_size > GTA4L_TOUCH_VENDOR_EXT4_INODE_MAX) ||
	    ((incompat & GTA4L_TOUCH_VENDOR_EXT4_UNSUPPORTED) != 0u)) {
		return vfail(reason,
		    (incompat & GTA4L_TOUCH_VENDOR_EXT4_UNSUPPORTED) ?
		    GTA4L_TOUCH_VENDOR_EXT4_FEATURES :
		    GTA4L_TOUCH_VENDOR_BAD_EXT4_MAGIC);
	}
	return 1;
}

static int
vleaves(const uint8_t *node, uint32_t node_bytes, struct extent_run *runs,
    uint32_t capacity, uint32_t *count)
{
	uint16_t entries;
	uint16_t max;
	uint32_t index;

	if ((node_bytes < 12u) ||
	    (vget16(node) != GTA4L_TOUCH_VENDOR_EXT4_EXTENT_MAGIC) ||
	    (vget16(node + 6u) != 0u)) {
		return 0;
	}
	entries = vget16(node + 2u);
	max = vget16(node + 4u);
	if ((entries > max) || (entries > (node_bytes - 12u) / 12u)) {
		return 0;
	}
	for (index = 0; index < entries; index++) {
		const uint8_t *e = node + 12u + index * 12u;
		uint64_t logical = vget32(e);
		uint64_t length = vget16(e + 4u) & 0x7fffu;
		uint64_t high = vget16(e + 6u);
		uint64_t low = vget32(e + 8u);

		if ((length == 0u) || (*count >= capacity)) {
			return 0;
		}
		runs[*count].logical = logical;
		runs[*count].physical = (high << 32) | low;
		runs[*count].blocks = length;
		(*count)++;
	}
	return 1;
}

/* Leaf nodes directly, or one index level. Deeper trees are not used by the
 * firmware directories or files; following them would need a 4 KiB frame per
 * level, which the kernel stack cannot spare. */
static int
vwalk(struct vendor_ext4 *fs, const uint8_t *node, uint32_t node_bytes,
    struct extent_run *runs, uint32_t capacity, uint32_t *count)
{
	uint16_t entries;
	uint16_t max;
	uint16_t depth;
	uint64_t children[8];
	uint32_t child_count = 0u;
	uint32_t index;

	if ((node_bytes < 12u) ||
	    (vget16(node) != GTA4L_TOUCH_VENDOR_EXT4_EXTENT_MAGIC)) {
		return 0;
	}
	entries = vget16(node + 2u);
	max = vget16(node + 4u);
	depth = vget16(node + 6u);
	if ((entries > max) || (entries > (node_bytes - 12u) / 12u)) {
		return 0;
	}
	if (depth == 0u) {
		return vleaves(node, node_bytes, runs, capacity, count);
	}
	if ((depth != 1u) || (entries > 8u)) {
		return 0;
	}
	for (index = 0; index < entries; index++) {
		const uint8_t *e = node + 12u + index * 12u;

		children[child_count++] = ((uint64_t)vget16(e + 8u) << 32) |
		    vget32(e + 4u);
	}
	for (index = 0; index < child_count; index++) {
		if (!vread_block(fs, children[index], fs->block) ||
		    !vleaves(fs->block, fs->block_size, runs, capacity,
		    count)) {
			return 0;
		}
	}
	return 1;
}

static int
vinode(struct vendor_ext4 *fs, uint32_t number, uint8_t *record)
{
	uint8_t desc[GTA4L_TOUCH_VENDOR_BLOCK_BYTES];
	uint64_t group;
	uint64_t index;
	uint64_t table;
	uint64_t desc_at;
	uint64_t offset;
	uint64_t at;
	uint32_t within;
	uint32_t table_lo;

	if ((number == 0u) || (number > fs->inodes_count)) {
		return 0;
	}
	group = (number - 1u) / fs->inodes_per_group;
	index = (number - 1u) % fs->inodes_per_group;
	desc_at = group * fs->desc_size;
	if (desc_at / fs->block_size > UINT64_MAX / fs->block_size) {
		return 0;
	}
	if (!vread_block(fs, (fs->first_data_block + 1u) +
	    desc_at / fs->block_size, desc)) {
		return 0;
	}
	table_lo = vget32(desc + (desc_at % fs->block_size) + 8u);
	table = table_lo;
	if (fs->desc_size >= 64u) {
		table |= (uint64_t)vget32(desc + (desc_at % fs->block_size) +
		    40u) << 32;
	}
	if (table == 0u) {
		return 0;
	}
	offset = index * fs->inode_size;
	at = offset / fs->block_size;
	within = (uint32_t)(offset % fs->block_size);
	if (within + fs->inode_size > fs->block_size) {
		return 0;
	}
	if (!vread_block(fs, table + at, fs->block)) {
		return 0;
	}
	memcpy(record, fs->block + within,
	    fs->inode_size > GTA4L_TOUCH_VENDOR_EXT4_INODE_KEEP ?
	    GTA4L_TOUCH_VENDOR_EXT4_INODE_KEEP : fs->inode_size);
	return 1;
}

/* Scan one linear directory block for `name`. */
static uint32_t
vlookup_block(const uint8_t *block, uint32_t bytes, const char *name)
{
	uint32_t at = 0u;
	uint32_t name_bytes = (uint32_t)strlen(name);

	while (at + 8u <= bytes) {
		uint32_t inode = vget32(block + at);
		uint16_t rec_len = vget16(block + at + 4u);
		uint8_t name_len = block[at + 6u];

		if ((rec_len < 8u) || ((rec_len & 3u) != 0u) ||
		    (at + rec_len > bytes)) {
			return 0u;
		}
		if ((inode != 0u) && (name_len == name_bytes) &&
		    (8u + (uint32_t)name_len <= rec_len) &&
		    (memcmp(block + at + 8u, name, name_bytes) == 0)) {
			return inode;
		}
		at += rec_len;
	}
	return 0u;
}

static uint32_t
vlookup(struct vendor_ext4 *fs, const uint8_t *inode, const char *name)
{
	struct extent_run runs[GTA4L_TOUCH_VENDOR_EXT4_MAX_EXTENTS];
	uint32_t count = 0u;
	uint32_t index;

	if ((vget16(inode) & 0xf000u) != 0x4000u) {
		return 0u;
	}
	if (!vwalk(fs, inode + 40u, 60u, runs,
	    GTA4L_TOUCH_VENDOR_EXT4_MAX_EXTENTS, &count)) {
		return 0u;
	}
	for (index = 0u; index < count; index++) {
		uint64_t n;

		for (n = 0u; n < runs[index].blocks; n++) {
			uint32_t found;

			if (!vread_block(fs, runs[index].physical + n,
			    fs->block)) {
				return 0u;
			}
			found = vlookup_block(fs->block, fs->block_size, name);
			if (found != 0u) {
				return found;
			}
		}
	}
	return 0u;
}

int
gta4l_touch_vendor_read_file(const struct gta4l_touch_vendor_io *io,
    const struct gta4l_touch_vendor_map *map, const char *name,
    uint8_t *destination, uint32_t capacity, uint32_t *bytes,
    uint32_t *reason)
{
	struct vendor_ext4 fs;
	struct extent_run runs[GTA4L_TOUCH_VENDOR_EXT4_MAX_EXTENTS];
	uint8_t inode[GTA4L_TOUCH_VENDOR_EXT4_INODE_KEEP];
	uint32_t count = 0u;
	uint32_t firmware;
	uint32_t file;
	uint64_t size;
	uint32_t index;

	if (reason != 0) {
		*reason = GTA4L_TOUCH_VENDOR_OK;
	}
	if ((name == 0) || (destination == 0) || (bytes == 0) ||
	    (name[0] == '\0')) {
		return vfail(reason, GTA4L_TOUCH_VENDOR_BAD_ARGUMENT);
	}
	if (!vopen(&fs, io, map, reason)) {
		return 0;
	}
	if (!vinode(&fs, GTA4L_TOUCH_VENDOR_EXT4_ROOT_INODE, inode)) {
		return vfail(reason, GTA4L_TOUCH_VENDOR_EXT4_INODE);
	}
	firmware = vlookup(&fs, inode, "firmware");
	if (firmware == 0u) {
		return vfail(reason, GTA4L_TOUCH_VENDOR_EXT4_DIR);
	}
	if (!vinode(&fs, firmware, inode)) {
		return vfail(reason, GTA4L_TOUCH_VENDOR_EXT4_INODE);
	}
	file = vlookup(&fs, inode, name);
	if (file == 0u) {
		return vfail(reason, GTA4L_TOUCH_VENDOR_NOT_FOUND);
	}
	if (!vinode(&fs, file, inode)) {
		return vfail(reason, GTA4L_TOUCH_VENDOR_EXT4_INODE);
	}
	if ((vget16(inode) & 0xf000u) != 0x8000u) {
		return vfail(reason, GTA4L_TOUCH_VENDOR_EXT4_FILE);
	}
	size = vget32(inode + 4u) | ((uint64_t)vget32(inode + 108u) << 32);
	if ((size == 0u) || (size > capacity) ||
	    (size > GTA4L_TOUCH_VENDOR_EXT4_MAX_FILE_BYTES)) {
		return vfail(reason, (size == 0u) ?
		    GTA4L_TOUCH_VENDOR_EXT4_FILE : GTA4L_TOUCH_VENDOR_TOO_LARGE);
	}
	if (!vwalk(&fs, inode + 40u, 60u, runs,
	    GTA4L_TOUCH_VENDOR_EXT4_MAX_EXTENTS, &count)) {
		return vfail(reason, GTA4L_TOUCH_VENDOR_EXT4_FILE);
	}
	for (index = 0u; index < count; index++) {
		uint64_t n;

		for (n = 0u; n < runs[index].blocks; n++) {
			uint64_t logical = runs[index].logical + n;
			uint64_t at = logical * fs.block_size;
			uint32_t take;

			if (at >= size) {
				break;
			}
			if (!vread_block(&fs, runs[index].physical + n,
			    fs.block)) {
				return vfail(reason, GTA4L_TOUCH_VENDOR_IO);
			}
			take = (uint32_t)(size - at);
			if (take > fs.block_size) {
				take = fs.block_size;
			}
			memcpy(destination + at, fs.block, take);
		}
	}
	*bytes = (uint32_t)size;
	return 1;
}

const char *
gta4l_touch_vendor_reason_string(uint32_t reason)
{
	switch (reason) {
	case GTA4L_TOUCH_VENDOR_OK:
		return "ok";
	case GTA4L_TOUCH_VENDOR_BAD_ARGUMENT:
		return "argument";
	case GTA4L_TOUCH_VENDOR_IO:
		return "io";
	case GTA4L_TOUCH_VENDOR_BAD_LP_MAGIC:
		return "lp magic";
	case GTA4L_TOUCH_VENDOR_LP_BOUNDS:
		return "lp bounds";
	case GTA4L_TOUCH_VENDOR_LP_NO_VENDOR:
		return "no vendor";
	case GTA4L_TOUCH_VENDOR_BAD_EXT4_MAGIC:
		return "ext4 magic";
	case GTA4L_TOUCH_VENDOR_EXT4_INODE:
		return "ext4 inode";
	case GTA4L_TOUCH_VENDOR_EXT4_DIR:
		return "ext4 dir";
	case GTA4L_TOUCH_VENDOR_EXT4_FILE:
		return "ext4 file";
	case GTA4L_TOUCH_VENDOR_TOO_LARGE:
		return "too large";
	case GTA4L_TOUCH_VENDOR_NOT_FOUND:
		return "not found";
	case GTA4L_TOUCH_VENDOR_EXT4_FEATURES:
		return "ext4 features";
	default:
		return "unknown";
	}
}
