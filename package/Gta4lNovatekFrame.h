// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// gta4l Novatek NT36523 touch frame format.
//
// The controller returns 65 bytes from the event buffer: ten 6-byte touch
// records followed by four high pressure bytes and a checksum. The layout is
// the one the tested Linux nt36523 SPI driver uses on the same tablet; this
// header holds only the pure decode so the host test can pin it.

#ifndef GTA4L_NOVATEK_FRAME_H
#define GTA4L_NOVATEK_FRAME_H

#include <stdint.h>

#define GTA4L_NOVATEK_FRAME_BYTES 65u
#define GTA4L_NOVATEK_FINGER_BYTES 6u
#define GTA4L_NOVATEK_MAX_FINGERS 10u
#define GTA4L_NOVATEK_MAX_PRESSURE 1000u

struct gta4l_novatek_contact {
	uint8_t id;
	uint16_t x;
	uint16_t y;
	uint16_t major;
	uint16_t pressure;
};

/* 1 when the trailing byte is the two's complement of the first 64. */
static inline int
gta4l_novatek_frame_checksum(const uint8_t *data)
{
	uint32_t sum = 0u;
	uint32_t at;

	for (at = 0u; at + 1u < GTA4L_NOVATEK_FRAME_BYTES; at++) {
		sum += data[at];
	}
	return (((~sum + 1u) & 0xffu) == data[GTA4L_NOVATEK_FRAME_BYTES - 1u]) ?
	    1 : 0;
}

/* Decode one frame into `out`. Returns the contact count; 0 when the
 * checksum fails, every finger is up, or a record is out of range. */
static inline uint32_t
gta4l_novatek_frame_decode(const uint8_t *data,
    struct gta4l_novatek_contact *out, uint32_t max,
    uint16_t max_x, uint16_t max_y)
{
	uint32_t count = 0u;
	uint32_t at;

	if (gta4l_novatek_frame_checksum(data) == 0) {
		return 0u;
	}
	for (at = 0u; at < GTA4L_NOVATEK_MAX_FINGERS; at++) {
		const uint8_t *p = data + at * GTA4L_NOVATEK_FINGER_BYTES;
		uint32_t id = p[0] >> 3;
		uint32_t status = p[0] & 0x07u;
		uint32_t x;
		uint32_t y;
		uint32_t pressure;

		if ((id == 0u) || (id > GTA4L_NOVATEK_MAX_FINGERS)) {
			continue;
		}
		/* 1 is finger down, 2 is finger moving. */
		if ((status != 0x01u) && (status != 0x02u)) {
			continue;
		}
		if (count >= max) {
			break;
		}
		x = ((uint32_t)p[1] << 4) | (p[3] >> 4);
		y = ((uint32_t)p[2] << 4) | (p[3] & 0x0fu);
		if ((max_x == 0u) || (max_y == 0u) ||
		    (x >= max_x) || (y >= max_y)) {
			continue;
		}
		pressure = p[5];
		if (at < 2u) {
			pressure |= (uint32_t)data[62u + at] << 8;
		}
		if (pressure == 0u) {
			pressure = 1u;
		}
		if (pressure > GTA4L_NOVATEK_MAX_PRESSURE) {
			pressure = GTA4L_NOVATEK_MAX_PRESSURE;
		}
		out[count].id = (uint8_t)id;
		out[count].x = (uint16_t)x;
		out[count].y = (uint16_t)y;
		out[count].major = (p[4] != 0u) ? p[4] : 1u;
		out[count].pressure = (uint16_t)pressure;
		count++;
	}
	return count;
}

#endif /* GTA4L_NOVATEK_FRAME_H */
