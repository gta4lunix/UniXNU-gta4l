// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Host driver for the portable gta4l log-window policy and codecs. It prints
// one line per invocation so the Python test can assert accept/deny and the
// exact reason, and it can emit a synthetic 16 MiB window that the Python
// decoder must reproduce. It never touches a device or a real image.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "Gta4lLogRing.h"

static int
usage(void)
{
	fprintf(stderr,
	    "usage: harness plan FIRST LAST ROOT RESERVE GUARD\n"
	    "       harness sector FIRST LAST ROOT RESERVE GUARD "
	    "LBA SECTORS\n"
	    "       harness chunk CAPACITY NEXT BUFX MAX\n"
	    "       harness text-start CAPACITY BUFX ZERO_INDEX\n"
	    "       harness header GEN LBA SEQ\n"
	    "       harness newest A_GEN B_GEN\n"
	    "       harness block GEN SEQ OFFSET BYTES\n"
	    "       harness slot SEQ\n"
	    "       harness header-file PATH INDEX\n"
	    "       harness block-file PATH INDEX\n"
	    "       harness window DIR GEN\n"
	    "       harness reason N\n");
	return 2;
}

static uint64_t
arg(const char *text)
{
	return strtoull(text, 0, 0);
}

static int
build(const char *const *argv, struct gta4l_log_plan *plan,
    uint32_t *reason)
{
	struct gta4l_log_geometry geometry;

	memset(&geometry, 0, sizeof(geometry));
	geometry.partition_first_lba = arg(argv[2]);
	geometry.partition_last_lba = arg(argv[3]);
	geometry.root_image_bytes = arg(argv[4]);
	geometry.reserve_blocks = (uint32_t)arg(argv[5]);
	geometry.guard_blocks = (uint32_t)arg(argv[6]);
	return gta4l_log_plan_build(&geometry, plan, reason);
}

static void
deny(uint32_t reason)
{
	printf("deny reason=%u text=%s\n", reason,
	    gta4l_log_reason_string(reason));
}

static int
read_block(const char *path, uint32_t index, uint8_t *block)
{
	FILE *file;
	size_t bytes;

	file = fopen(path, "rb");
	if (file == NULL) {
		return 0;
	}
	if (fseek(file, (long)index * GTA4L_LOG_BLOCK_BYTES, SEEK_SET) != 0) {
		fclose(file);
		return 0;
	}
	bytes = fread(block, 1u, GTA4L_LOG_BLOCK_BYTES, file);
	fclose(file);
	return bytes == GTA4L_LOG_BLOCK_BYTES;
}

static int
window(const char *directory, uint32_t generation)
{
	char path[4096];
	struct gta4l_log_header header;
	struct gta4l_log_block block;
	uint8_t *image;
	uint8_t *payload;
	uint8_t block_image[GTA4L_LOG_BLOCK_BYTES];
	uint8_t slot_image[GTA4L_LOG_BLOCK_BYTES];
	FILE *file;
	uint32_t seq;
	uint32_t slot;
	char text[64];
	int length;

	image = calloc(1u, GTA4L_LOG_WINDOW_BLOCKS * GTA4L_LOG_BLOCK_BYTES);
	payload = calloc(1u, GTA4L_LOG_PAYLOAD_BYTES);
	if ((image == NULL) || (payload == NULL)) {
		return 1;
	}
	memset(&header, 0, sizeof(header));
	header.generation = generation;
	header.seq = generation * 7u + 3u;
	header.first_lba = 0x03A00000u;
	header.window_blocks = GTA4L_LOG_WINDOW_BLOCKS;
	header.data_blocks = GTA4L_LOG_DATA_BLOCKS;
	slot = gta4l_log_header_encode(&header, slot_image);
	if (slot == 0xFFFFFFFFu) {
		return 1;
	}
	memcpy(image + (uint64_t)slot * GTA4L_LOG_BLOCK_BYTES, slot_image,
	    GTA4L_LOG_BLOCK_BYTES);
	for (seq = 0u; seq < 8u; seq++) {
		length = snprintf(text, sizeof(text), "gta4l log block %u\n",
		    seq);
		if (seq == 3u) {
			continue; /* hole */
		}
		memset(&block, 0, sizeof(block));
		block.generation = generation;
		block.seq = seq;
		block.msgbuf_offset = seq * 64u;
		block.bytes = (uint16_t)length;
		if (gta4l_log_block_encode(&block, (const uint8_t *)text,
		    block_image) == 0) {
			return 1;
		}
		if (seq == 5u) {
			/* A torn block: the payload no longer matches. */
			block_image[GTA4L_LOG_BLOCK_HEADER_BYTES] ^= 0x20u;
		}
		memcpy(image + (uint64_t)gta4l_log_block_slot(seq) *
		    GTA4L_LOG_BLOCK_BYTES, block_image,
		    GTA4L_LOG_BLOCK_BYTES);
	}
	snprintf(path, sizeof(path), "%s/log.bin", directory);
	file = fopen(path, "wb");
	if (file == NULL) {
		return 1;
	}
	if (fwrite(image, GTA4L_LOG_BLOCK_BYTES, GTA4L_LOG_WINDOW_BLOCKS,
	    file) != GTA4L_LOG_WINDOW_BLOCKS) {
		fclose(file);
		return 1;
	}
	fclose(file);
	free(image);
	free(payload);
	printf("ok blocks=6\n");
	return 0;
}

int
main(int argc, char **argv)
{
	struct gta4l_log_plan plan;
	struct gta4l_log_header header;
	struct gta4l_log_block block;
	uint32_t reason = GTA4L_LOG_OK;
	uint32_t slot = 0;
	uint8_t block_image[GTA4L_LOG_BLOCK_BYTES];
	uint8_t payload[GTA4L_LOG_PAYLOAD_BYTES];
	const uint8_t *decoded = NULL;
	int ok;

	if (argc < 2) {
		return usage();
	}
	if (strcmp(argv[1], "plan") == 0) {
		if (argc != 7) {
			return usage();
		}
		if (build((const char *const *)argv, &plan, &reason) != 0) {
			printf("ok usable=%llu first_block=%llu window=%llu "
			    "first_lba=%llu last_lba=%llu\n",
			    (unsigned long long)plan.usable_blocks,
			    (unsigned long long)plan.first_block,
			    (unsigned long long)plan.window_blocks,
			    (unsigned long long)plan.first_lba,
			    (unsigned long long)plan.last_lba);
		} else {
			deny(reason);
		}
		return 0;
	}
	if (strcmp(argv[1], "sector") == 0) {
		if (argc != 9) {
			return usage();
		}
		if (build((const char *const *)argv, &plan, &reason) == 0) {
			deny(reason);
			return 0;
		}
		if (gta4l_log_sector(&plan, arg(argv[7]),
		    (uint32_t)arg(argv[8]), &reason) != 0) {
			printf("ok first_lba=%llu last_lba=%llu\n",
			    (unsigned long long)plan.first_lba,
			    (unsigned long long)plan.last_lba);
		} else {
			deny(reason);
		}
		return 0;
	}
	if (strcmp(argv[1], "chunk") == 0) {
		struct gta4l_log_chunk chunk;

		if (argc != 6) {
			return usage();
		}
		ok = gta4l_log_chunk_next((uint32_t)arg(argv[2]),
		    (uint32_t)arg(argv[3]), (uint32_t)arg(argv[4]),
		    (uint32_t)arg(argv[5]), &chunk);
		if (ok) {
			printf("ok offset=%u bytes=%u\n", chunk.offset,
			    chunk.bytes);
		} else {
			printf("none\n");
		}
		return 0;
	}
	if (strcmp(argv[1], "text-start") == 0) {
		uint8_t *buffer;
		uint32_t capacity;
		uint32_t index;

		if (argc != 5) {
			return usage();
		}
		capacity = (uint32_t)arg(argv[2]);
		buffer = malloc(capacity);
		if (buffer == NULL) {
			return 1;
		}
		memset(buffer, 'a', capacity);
		index = (uint32_t)arg(argv[4]);
		if (index != 0xFFFFFFFFu) {
			buffer[index] = 0u;
		}
		printf("ok start=%u\n",
		    gta4l_log_text_start(buffer, capacity,
		    (uint32_t)arg(argv[3])));
		free(buffer);
		return 0;
	}
	if (strcmp(argv[1], "header") == 0) {
		if (argc != 5) {
			return usage();
		}
		memset(&header, 0, sizeof(header));
		header.generation = (uint32_t)arg(argv[2]);
		header.first_lba = arg(argv[3]);
		header.seq = (uint32_t)arg(argv[4]);
		header.window_blocks = GTA4L_LOG_WINDOW_BLOCKS;
		header.data_blocks = GTA4L_LOG_DATA_BLOCKS;
		slot = gta4l_log_header_encode(&header, block_image);
		if (slot == 0xFFFFFFFFu) {
			printf("deny reason=1 text=bad argument\n");
			return 0;
		}
		ok = gta4l_log_header_decode(block_image, &header);
		if (ok) {
			printf("ok slot=%u generation=%u seq=%u "
			    "first_lba=%llu\n", slot, header.generation,
			    header.seq, (unsigned long long)header.first_lba);
		} else {
			printf("deny reason=1 text=bad argument\n");
		}
		return 0;
	}
	if (strcmp(argv[1], "newest") == 0) {
		uint8_t a[GTA4L_LOG_BLOCK_BYTES];
		uint8_t b[GTA4L_LOG_BLOCK_BYTES];

		if (argc != 4) {
			return usage();
		}
		memset(&header, 0, sizeof(header));
		header.generation = (uint32_t)arg(argv[2]);
		header.first_lba = 0x03A00000u;
		header.window_blocks = GTA4L_LOG_WINDOW_BLOCKS;
		header.data_blocks = GTA4L_LOG_DATA_BLOCKS;
		(void)gta4l_log_header_encode(&header, a);
		header.generation = (uint32_t)arg(argv[3]);
		(void)gta4l_log_header_encode(&header, b);
		ok = gta4l_log_header_newest(a, b, &header, &slot);
		if (ok) {
			printf("ok slot=%u generation=%u\n", slot,
			    header.generation);
		} else {
			printf("none\n");
		}
		return 0;
	}
	if (strcmp(argv[1], "block") == 0) {
		uint32_t bytes;

		if (argc != 6) {
			return usage();
		}
		bytes = (uint32_t)arg(argv[5]);
		if (bytes > GTA4L_LOG_PAYLOAD_BYTES) {
			printf("deny reason=1 text=bad argument\n");
			return 0;
		}
		memset(payload, (bytes != 0u) ? 'g' : 0, sizeof(payload));
		memset(&block, 0, sizeof(block));
		block.generation = (uint32_t)arg(argv[2]);
		block.seq = (uint32_t)arg(argv[3]);
		block.msgbuf_offset = (uint32_t)arg(argv[4]);
		block.bytes = (uint16_t)bytes;
		if (gta4l_log_block_encode(&block,
		    (bytes != 0u) ? payload : NULL, block_image) == 0) {
			printf("deny reason=1 text=bad argument\n");
			return 0;
		}
		ok = gta4l_log_block_decode(block_image, &block, &decoded);
		if (ok && (decoded == block_image + GTA4L_LOG_BLOCK_HEADER_BYTES) &&
		    ((decoded[0] == 'g') || (bytes == 0u))) {
			printf("ok generation=%u seq=%u offset=%u bytes=%u\n",
			    block.generation, block.seq, block.msgbuf_offset,
			    block.bytes);
		} else {
			printf("deny reason=1 text=bad argument\n");
		}
		return 0;
	}
	if (strcmp(argv[1], "slot") == 0) {
		if (argc != 3) {
			return usage();
		}
		printf("ok slot=%u\n", gta4l_log_block_slot(
		    (uint32_t)arg(argv[2])));
		return 0;
	}
	if (strcmp(argv[1], "header-file") == 0) {
		if (argc != 4) {
			return usage();
		}
		if (!read_block(argv[2], (uint32_t)arg(argv[3]),
		    block_image)) {
			return 1;
		}
		if (gta4l_log_header_decode(block_image, &header)) {
			printf("ok generation=%u seq=%u\n",
			    header.generation, header.seq);
		} else {
			printf("deny reason=1 text=bad argument\n");
		}
		return 0;
	}
	if (strcmp(argv[1], "block-file") == 0) {
		if (argc != 4) {
			return usage();
		}
		if (!read_block(argv[2], (uint32_t)arg(argv[3]),
		    block_image)) {
			return 1;
		}
		if (gta4l_log_block_decode(block_image, &block, &decoded)) {
			printf("ok generation=%u seq=%u bytes=%u\n",
			    block.generation, block.seq, block.bytes);
		} else {
			printf("deny reason=1 text=bad argument\n");
		}
		return 0;
	}
	if (strcmp(argv[1], "window") == 0) {
		if (argc != 4) {
			return usage();
		}
		return window(argv[2], (uint32_t)arg(argv[3]));
	}
	if (strcmp(argv[1], "reason") == 0) {
		if (argc != 3) {
			return usage();
		}
		printf("%s\n", gta4l_log_reason_string((uint32_t)arg(argv[2])));
		return 0;
	}
	return usage();
}
