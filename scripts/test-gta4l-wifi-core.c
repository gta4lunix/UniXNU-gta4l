/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit tests for the portable gta4l WCN3990 control-plane core. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "Gta4lWifiCore.h"

/* Wire-size invariants checked at compile time. */
_Static_assert(sizeof(struct gta4l_wifi_smem_partition) == 24u,
    "SMEM partition state size");
_Static_assert(GTA4L_WIFI_GLINK_HEADER_SIZE == 8u, "GLINK header");
_Static_assert(GTA4L_WIFI_QRTR_HEADER_SIZE == 32u, "QRTR header");
_Static_assert(GTA4L_WIFI_QMI_HEADER_SIZE == 7u, "QMI header");
_Static_assert(GTA4L_WIFI_SMMU_L3_PAGES == 4u, "SMMU L3 pages");

#define CHECK(x) do { \
	if (!(x)) { \
		fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); \
		exit(1); \
	} \
} while (0)

static unsigned checks;

static void
check_equals(const void *left, const void *right, size_t length, int line)
{
	if (memcmp(left, right, length) != 0) {
		fprintf(stderr, "line %d: byte comparison failed\n", line);
		exit(1);
	}
	checks++;
}

#define CHECK_BYTES(a, b, n) check_equals((a), (b), (n), __LINE__)
#define CHECK_EQ(a, b) do { \
	if ((a) != (b)) { \
		fprintf(stderr, "%s:%d: %s != %s\n", __FILE__, __LINE__, \
		    #a, #b); \
		exit(1); \
	} \
	checks++; \
} while (0)

static void
put16(uint8_t *p, uint16_t value)
{
	p[0] = (uint8_t)value;
	p[1] = (uint8_t)(value >> 8);
}

static void
put32(uint8_t *p, uint32_t value)
{
	p[0] = (uint8_t)value;
	p[1] = (uint8_t)(value >> 8);
	p[2] = (uint8_t)(value >> 16);
	p[3] = (uint8_t)(value >> 24);
}

static void
put64(uint8_t *p, uint64_t value)
{
	put32(p, (uint32_t)value);
	put32(p + 4, (uint32_t)(value >> 32));
}

static uint32_t
get32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t
get16(const uint8_t *p)
{
	return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

/* ---- SMEM fixture ---------------------------------------------------- */
#define SMEM_BYTES (2u * 1024u * 1024u)
#define SMEM_GLOBAL_OFF 0x1000u
#define SMEM_MODEM_OFF 0x4000u
#define SMEM_PROTECTED_OFF 0x8000u
#define SMEM_GLOBAL_BYTES 0x1000u
#define SMEM_MODEM_BYTES 0x2000u

struct smem_buffer {
	uint8_t *data;
	uint32_t bytes;
	uint32_t reads;
	uint32_t writes;
	uint32_t fail_offset;
	uint32_t fail_length;
	int fail_all;
	const uint32_t *allowed_start;
	const uint32_t *allowed_end;
};

static int
smem_read_callback(void *context, uint32_t offset, void *destination,
    uint32_t bytes)
{
	struct smem_buffer *buffer = context;

	buffer->reads++;
	if (buffer->fail_all) {
		return 1;
	}
	if (buffer->fail_length != 0u && offset == buffer->fail_offset &&
	    bytes == buffer->fail_length) {
		return 1;
	}
	if (offset > buffer->bytes || bytes > buffer->bytes - offset) {
		return 1;
	}
	memcpy(destination, buffer->data + offset, bytes);
	return 0;
}

static int
smem_write_callback(void *context, uint32_t offset, const void *source,
    uint32_t bytes)
{
	struct smem_buffer *buffer = context;

	buffer->writes++;
	if (buffer->fail_all) {
		return 1;
	}
	if ((source == NULL && bytes != 0u) || offset > buffer->bytes ||
	    bytes > buffer->bytes - offset) {
		return 1;
	}
	if (bytes != 0u) {
		memcpy(buffer->data + offset, source, bytes);
	}
	return 0;
}

static void
smem_partition(uint8_t *smem, uint32_t offset, uint32_t bytes, uint16_t host0,
    uint16_t host1, uint32_t uncached, uint32_t cached,
    uint32_t cacheline)
{
	put32(smem + offset + 0, 0x54525024u);
	put16(smem + offset + 4, host0);
	put16(smem + offset + 6, host1);
	put32(smem + offset + 8, bytes);
	put32(smem + offset + 12, uncached);
	put32(smem + offset + 16, cached);
	put32(smem + offset + 20, cacheline);
}

static void
smem_toc_entry(uint8_t *entry, uint32_t offset, uint32_t bytes,
    uint16_t host0, uint16_t host1, uint32_t cacheline)
{
	memset(entry, 0, 48u);
	put32(entry + 0, offset);
	put32(entry + 4, bytes);
	put16(entry + 12, host0);
	put16(entry + 14, host1);
	put32(entry + 16, cacheline);
}

static void
smem_item_header(uint8_t *p, uint16_t item, uint32_t bytes, uint16_t pad,
    uint16_t gap)
{
	put16(p + 0, 0xa5a5u);
	put16(p + 2, item);
	put32(p + 4, bytes);
	put16(p + 8, pad);
	put16(p + 10, gap);
	put32(p + 12, 0u);
}

static void
build_smem(uint8_t *smem)
{
	uint32_t toc = SMEM_BYTES - GTA4L_WIFI_SMEM_TOC_SIZE;
	uint32_t modem = SMEM_MODEM_OFF;
	uint32_t uncached_off = 32u;
	uint32_t item_off = modem + uncached_off + 16u;
	uint32_t cached_off = SMEM_MODEM_BYTES - 64u;
	uint8_t *smp;
	uint8_t *entry;

	memset(smem, 0, SMEM_BYTES);

	/* Corrupt protected partition payload and header: it must not be read. */
	memset(smem + SMEM_PROTECTED_OFF, 0xee, 0x400u);

	smem_partition(smem, SMEM_GLOBAL_OFF, SMEM_GLOBAL_BYTES,
	    GTA4L_WIFI_SMEM_HOST_GLOBAL, GTA4L_WIFI_SMEM_HOST_GLOBAL,
	    32u, SMEM_GLOBAL_BYTES, 32u);
	smem_partition(smem, SMEM_MODEM_OFF, SMEM_MODEM_BYTES,
	    GTA4L_WIFI_SMEM_HOST_MODEM, GTA4L_WIFI_SMEM_HOST_APPS,
	    32u + 16u + 256u, SMEM_MODEM_BYTES - 64u - 128u, 64u);

	/* Ascending item 435: SMP2P inbound state, 256-byte item, 4 pad. */
	smem_item_header(smem + modem + uncached_off, 435u, 256u, 4u, 0u);
	smp = smem + item_off;
	put32(smp + 0, 0x504d5324u);
	smp[4] = 2u;          /* version */
	smp[5] = 3u;          /* features byte 0 */
	smp[6] = 0x12u;
	smp[7] = 0x34u;
	put16(smp + 8, GTA4L_WIFI_SMEM_HOST_MODEM);
	put16(smp + 10, GTA4L_WIFI_SMEM_HOST_APPS);
	put16(smp + 12, 3u);
	put16(smp + 14, 2u);
	put32(smp + 16, 0x0000a5a5u);
	memcpy(smp + 20, "other", 6u);
	put32(smp + 36, 0x10u);
	memcpy(smp + 40, "slave-kernel", 13u);
	put32(smp + 56, 0x86u);

	/* Cached item 478 at the end of the modem partition. */
	smem_item_header(smem + modem + cached_off, 478u, 128u, 8u, 0u);
	memset(smem + modem + cached_off - 128u, 0x3c, 128u);

	/* $TOC with an ignored protected partition first. */
	put32(smem + toc + 0, 0x434f5424u);
	put32(smem + toc + 4, 1u);
	put32(smem + toc + 8, 3u);
	entry = smem + toc + 32u;
	smem_toc_entry(entry + 0, SMEM_PROTECTED_OFF, 0x400u, 3u, 4u, 64u);
	smem_toc_entry(entry + 48, SMEM_GLOBAL_OFF, SMEM_GLOBAL_BYTES,
	    GTA4L_WIFI_SMEM_HOST_GLOBAL, GTA4L_WIFI_SMEM_HOST_GLOBAL, 32u);
	smem_toc_entry(entry + 96, SMEM_MODEM_OFF, SMEM_MODEM_BYTES,
	    GTA4L_WIFI_SMEM_HOST_MODEM, GTA4L_WIFI_SMEM_HOST_APPS, 64u);
}

static void
test_smem(void)
{
	static uint8_t smem[SMEM_BYTES];
	static uint8_t copy[SMEM_BYTES];
	struct smem_buffer buffer;
	struct gta4l_wifi_smem_reader reader;
	struct gta4l_wifi_smem_layout layout;
	struct gta4l_wifi_smem_item item;
	struct gta4l_wifi_smp2p_state state;
	uint32_t reads;

	build_smem(smem);
	memset(&buffer, 0, sizeof(buffer));
	buffer.data = smem;
	buffer.bytes = SMEM_BYTES;
	reader.context = &buffer;
	reader.bytes = SMEM_BYTES;
	reader.read = smem_read_callback;
	CHECK_EQ(gta4l_wifi_smem_parse_layout(&reader, &layout), GTA4L_WIFI_OK);
	CHECK_EQ(layout.count, 3u);
	CHECK(layout.has_global && layout.has_modem);
	CHECK_EQ(layout.global.offset, SMEM_GLOBAL_OFF);
	CHECK_EQ(layout.global.uncached, 32u);
	CHECK_EQ(layout.modem.offset, SMEM_MODEM_OFF);
	CHECK_EQ(layout.modem.cacheline, 64u);
	CHECK_EQ(layout.modem.host0, GTA4L_WIFI_SMEM_HOST_MODEM);
	CHECK_EQ(layout.modem.host1, GTA4L_WIFI_SMEM_HOST_APPS);

	CHECK_EQ(gta4l_wifi_smem_find_item(&reader, &layout,
	    GTA4L_WIFI_SMEM_HOST_MODEM, GTA4L_WIFI_SMEM_HOST_APPS, 435u,
	    &item), GTA4L_WIFI_OK);
	CHECK_EQ(item.offset, SMEM_MODEM_OFF + 32u + 16u);
	CHECK_EQ(item.bytes, 252u);
	CHECK_EQ(gta4l_wifi_smp2p_parse_inbound(&reader, &item, &state),
	    GTA4L_WIFI_OK);
	CHECK_EQ(state.version, 2u);
	CHECK_EQ(state.features, 0x00341203u);
	CHECK_EQ(state.flags, 0x0000a5a5u);
	CHECK_EQ(state.valid, 2u);
	CHECK_EQ(state.has_slave, 1u);
	CHECK_EQ(state.state, 0x86u);

	/* The host order is symmetric for the APPS<->MODEM pair. */
	CHECK_EQ(gta4l_wifi_smem_find_item(&reader, &layout,
	    GTA4L_WIFI_SMEM_HOST_APPS, GTA4L_WIFI_SMEM_HOST_MODEM, 478u,
	    &item), GTA4L_WIFI_OK);
	CHECK_EQ(item.offset, SMEM_MODEM_OFF + (SMEM_MODEM_BYTES - 64u) - 128u);
	CHECK_EQ(item.bytes, 120u);

	/* No reads are performed for a protected host pair. */
	reads = buffer.reads;
	CHECK_EQ(gta4l_wifi_smem_find_item(&reader, &layout, 3u, 4u, 435u,
	    &item), GTA4L_WIFI_UNSUPPORTED);
	CHECK_EQ(buffer.reads, reads);
	CHECK_EQ(gta4l_wifi_smem_find_item(&reader, &layout,
	    GTA4L_WIFI_SMEM_HOST_GLOBAL, GTA4L_WIFI_SMEM_HOST_MODEM, 435u,
	    &item), GTA4L_WIFI_UNSUPPORTED);
	CHECK_EQ(buffer.reads, reads);

	/* Missing item in a valid partition is ABSENT. */
	CHECK_EQ(gta4l_wifi_smem_find_item(&reader, &layout,
	    GTA4L_WIFI_SMEM_HOST_GLOBAL, GTA4L_WIFI_SMEM_HOST_GLOBAL, 1u,
	    &item), GTA4L_WIFI_ABSENT);

	/* IO error propagation. */
	buffer.fail_all = 1;
	CHECK_EQ(gta4l_wifi_smem_parse_layout(&reader, &layout),
	    GTA4L_WIFI_IO);
	buffer.fail_all = 0;

	/* Invalid TOC and malformed entries. */
	memcpy(copy, smem, SMEM_BYTES);
	{
		struct smem_buffer bad;
		struct gta4l_wifi_smem_reader bad_reader;
		uint32_t toc = SMEM_BYTES - GTA4L_WIFI_SMEM_TOC_SIZE;

		memset(&bad, 0, sizeof(bad));
		bad.data = copy;
		bad.bytes = SMEM_BYTES;
		bad_reader.context = &bad;
		bad_reader.bytes = SMEM_BYTES;
		bad_reader.read = smem_read_callback;
		put32(copy + toc, 0xdeadbeefu);
		CHECK_EQ(gta4l_wifi_smem_parse_layout(&bad_reader, &layout),
		    GTA4L_WIFI_UNSUPPORTED);
		put32(copy + toc, 0x434f5424u);
		put32(copy + toc + 8, 1000u);
		CHECK_EQ(gta4l_wifi_smem_parse_layout(&bad_reader, &layout),
		    GTA4L_WIFI_FORMAT);
		put32(copy + toc + 8, 3u);
		/* bad cacheline in modem entry */
		put32(copy + toc + 32u + 96u + 16u, 48u);
		CHECK_EQ(gta4l_wifi_smem_parse_layout(&bad_reader, &layout),
		    GTA4L_WIFI_FORMAT);
		put32(copy + toc + 32u + 96u + 16u, 64u);
		/* truncated reader span */
		bad_reader.bytes = 100u;
		CHECK_EQ(gta4l_wifi_smem_parse_layout(&bad_reader, &layout),
		    GTA4L_WIFI_BOUNDS);
	}
	/* SMP2P parser rejects short items and a corrupt host header. */
	CHECK_EQ(gta4l_wifi_smp2p_parse_inbound(&reader, &item, &state),
	    GTA4L_WIFI_FORMAT);
	{
		struct gta4l_wifi_smem_item smp_item = {
			SMEM_MODEM_OFF + 32u + 16u, 252u
		};
		uint32_t saved = get32(copy + SMEM_MODEM_OFF + 32u + 16u + 8u);

		/* Restore a valid header from the original fixture then swap hosts. */
		memcpy(copy, smem, SMEM_BYTES);
		buffer.data = copy;
		put16(copy + SMEM_MODEM_OFF + 32u + 16u + 8u, 0u);
		buffer.reads = 0;
		CHECK_EQ(gta4l_wifi_smp2p_parse_inbound(&reader, &smp_item,
		    &state), GTA4L_WIFI_FORMAT);
		put16(copy + SMEM_MODEM_OFF + 32u + 16u + 8u,
		    GTA4L_WIFI_SMEM_HOST_MODEM);
		buffer.data = smem;
		(void)saved;
		CHECK_EQ(gta4l_wifi_smp2p_parse_inbound(&reader, &smp_item,
		    &state), GTA4L_WIFI_OK);
	}
}

/* ---- RPM / GLINK / QRTR / QMI / WLFW tests --------------------------- */
static void
test_rpm(void)
{
	struct gta4l_wifi_rpm_value values[8];
	uint8_t packet[256];
	static const uint8_t expected_prefix[] = {
		0x72, 0x65, 0x71, 0x00, 0x38, 0x00, 0x00, 0x00,
		0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x6c, 0x64, 0x6f, 0x61, 0x08, 0x00, 0x00, 0x00,
		0x24, 0x00, 0x00, 0x00
	};
	size_t length;
	size_t i;

	values[0].key = GTA4L_WIFI_RPM_KEY_SWEN;
	values[0].value = 1u;
	values[1].key = GTA4L_WIFI_RPM_KEY_UV;
	values[1].value = 640000u;
	values[2].key = GTA4L_WIFI_RPM_KEY_MA;
	values[2].value = 100u;
	length = gta4l_wifi_rpm_build(packet, sizeof(packet), 7u,
	    GTA4L_WIFI_RPM_STATE_ACTIVE, GTA4L_WIFI_RPM_RES_LDOA,
	    GTA4L_WIFI_RPM_LDO_L8, values, 3u);
	CHECK_EQ(length, 8u + 20u + 3u * 12u);
	CHECK_BYTES(packet, expected_prefix, sizeof(expected_prefix));
	CHECK_EQ(get32(packet + 28), GTA4L_WIFI_RPM_KEY_SWEN);
	CHECK_EQ(get32(packet + 32), 4u);
	CHECK_EQ(get32(packet + 36), 1u);
	CHECK_EQ(get32(packet + 40), GTA4L_WIFI_RPM_KEY_UV);
	CHECK_EQ(get32(packet + 48), 640000u);
	CHECK_EQ(get32(packet + 52), GTA4L_WIFI_RPM_KEY_MA);
	CHECK_EQ(get32(packet + 60), 100u);
	CHECK_EQ(gta4l_wifi_rpm_build(packet, length - 1u, 7u, 0u,
	    GTA4L_WIFI_RPM_RES_LDOA, GTA4L_WIFI_RPM_LDO_L8, values, 3u),
	    0u);
	CHECK_EQ(gta4l_wifi_rpm_build(packet, sizeof(packet), 7u, 0u,
	    GTA4L_WIFI_RPM_RES_LDOA, GTA4L_WIFI_RPM_LDO_L8, values, 0u),
	    0u);
	CHECK_EQ(gta4l_wifi_rpm_build(packet, sizeof(packet), 7u, 0u,
	    GTA4L_WIFI_RPM_RES_LDOA, GTA4L_WIFI_RPM_LDO_L8, NULL, 1u),
	    0u);
	/* Eight values fit; the max count is enforced before any write. */
	for (i = 0; i < 8u; i++) {
		values[i].key = (uint32_t)i;
		values[i].value = (uint32_t)i;
	}
	CHECK_EQ(gta4l_wifi_rpm_build(packet, sizeof(packet), 1u, 0u,
	    GTA4L_WIFI_RPM_RES_LDOA, 8u, values, 8u), 28u + 96u);
	values[0].key = GTA4L_WIFI_RPM_KEY_RATE;
	values[0].value = GTA4L_WIFI_RPM_DDR_MAX_KHZ;
	length = gta4l_wifi_rpm_build(packet, sizeof(packet), 8u,
	    GTA4L_WIFI_RPM_STATE_ACTIVE, GTA4L_WIFI_RPM_RES_MEM_CLK,
	    GTA4L_WIFI_RPM_RES_ID_BIMC, values, 1u);
	CHECK_EQ(length, 28u + 12u);
	CHECK_EQ(get32(packet + 16), GTA4L_WIFI_RPM_RES_MEM_CLK);
	CHECK_EQ(get32(packet + 20), GTA4L_WIFI_RPM_RES_ID_BIMC);
	CHECK_EQ(get32(packet + 28), GTA4L_WIFI_RPM_KEY_RATE);
	CHECK_EQ(get32(packet + 32), 4u);
	CHECK_EQ(get32(packet + 36), 1804800u);
}

static void
test_glink_qrtr(void)
{
	struct gta4l_wifi_glink_header header = { 0, 1, 0x12345678u };
	struct gta4l_wifi_glink_header parsed;
	const uint8_t *payload = NULL;
	size_t payload_length = 0;
	uint8_t out[128];
	uint8_t expected[8] = { 0, 0, 1, 0, 0x78, 0x56, 0x34, 0x12 };
	size_t length;
	struct gta4l_wifi_qrtr_header qh = {
		.type = GTA4L_WIFI_QRTR_TYPE_NEW_SERVER,
		.src_node = 1u,
		.src_port = GTA4L_WIFI_QRTR_PORT_CTRL,
		.confirm_rx = 0u,
		.size = GTA4L_WIFI_QRTR_CTRL_SIZE,
		.dst_node = GTA4L_WIFI_QRTR_NODE_BCAST,
		.dst_port = GTA4L_WIFI_QRTR_PORT_CTRL
	};
	struct gta4l_wifi_qrtr_header qparsed;
	uint8_t ctrl[GTA4L_WIFI_QRTR_CTRL_SIZE];
	uint32_t service = 0;
	uint32_t version = 0;
	uint32_t instance = 0;
	uint32_t node = 0;
	uint32_t port = 0;
	int up = 0;

	CHECK_EQ(gta4l_wifi_glink_build(out, 7u, &header), 0u);
	CHECK_EQ(gta4l_wifi_glink_build(out, sizeof(out), &header), 8u);
	CHECK_BYTES(out, expected, sizeof(expected));
	CHECK_EQ(gta4l_wifi_glink_parse(out, 8u, &parsed, &payload,
	    &payload_length), GTA4L_WIFI_OK);
	CHECK_EQ(parsed.cmd, 0u);
	CHECK_EQ(parsed.param1, 1u);
	CHECK_EQ(parsed.param2, 0x12345678u);
	CHECK_EQ(payload_length, 0u);
	CHECK_EQ(gta4l_wifi_glink_parse(out, 7u, &parsed, &payload,
	    &payload_length), GTA4L_WIFI_FORMAT);

	put32(ctrl + 0, GTA4L_WIFI_QRTR_TYPE_NEW_SERVER);
	put32(ctrl + 4, GTA4L_WIFI_WLFW_SERVICE);
	put32(ctrl + 8, 0x1201u); /* version 1, instance 0x12 */
	put32(ctrl + 12, 0u);
	put32(ctrl + 16, 0x40u);
	length = gta4l_wifi_qrtr_build(out, sizeof(out), &qh, ctrl,
	    sizeof(ctrl));
	CHECK_EQ(length, 32u + 20u);
	CHECK_EQ(get32(out + 0), 1u);
	CHECK_EQ(get32(out + 4), GTA4L_WIFI_QRTR_TYPE_NEW_SERVER);
	CHECK_EQ(get32(out + 8), 1u);
	CHECK_EQ(get32(out + 12), GTA4L_WIFI_QRTR_PORT_CTRL);
	CHECK_EQ(get32(out + 16), 0u);
	CHECK_EQ(get32(out + 20), 20u);
	CHECK_EQ(get32(out + 24), GTA4L_WIFI_QRTR_NODE_BCAST);
	CHECK_EQ(get32(out + 28), GTA4L_WIFI_QRTR_PORT_CTRL);
	CHECK_EQ(gta4l_wifi_qrtr_parse(out, length, &qparsed, &payload,
	    &payload_length), GTA4L_WIFI_OK);
	CHECK_EQ(qparsed.type, GTA4L_WIFI_QRTR_TYPE_NEW_SERVER);
	CHECK_EQ(qparsed.dst_node, GTA4L_WIFI_QRTR_NODE_BCAST);
	CHECK_EQ(payload_length, 20u);
	CHECK_BYTES(payload, ctrl, sizeof(ctrl));
	CHECK_EQ(gta4l_wifi_qrtr_parse_server(out, length, &service, &version,
	    &instance, &node, &port, &up), GTA4L_WIFI_OK);
	CHECK_EQ(service, GTA4L_WIFI_WLFW_SERVICE);
	CHECK_EQ(version, 1u);
	CHECK_EQ(instance, 0x12u);
	CHECK_EQ(node, 0u);
	CHECK_EQ(port, 0x40u);
	CHECK_EQ(up, 1);

	/* DEL_SERVER maps to up=0. */
	qh.type = GTA4L_WIFI_QRTR_TYPE_DEL_SERVER;
	put32(ctrl + 0, GTA4L_WIFI_QRTR_TYPE_DEL_SERVER);
	CHECK_EQ(gta4l_wifi_qrtr_build(out, sizeof(out), &qh, ctrl,
	    sizeof(ctrl)), 52u);
	CHECK_EQ(gta4l_wifi_qrtr_parse_server(out, 52u, &service, &version,
	    &instance, &node, &port, &up), GTA4L_WIFI_OK);
	CHECK_EQ(up, 0);
	CHECK_EQ(gta4l_wifi_qrtr_parse_server(out, 51u, &service, &version,
	    &instance, &node, &port, &up), GTA4L_WIFI_FORMAT);
	put32(out + 20, 21u);
	CHECK_EQ(gta4l_wifi_qrtr_parse(out, 52u, &qparsed, &payload,
	    &payload_length), GTA4L_WIFI_FORMAT);

	/* Data payload is zero-padded to four bytes. */
	{
		uint8_t data[5] = { 1, 2, 3, 4, 5 };
		struct gta4l_wifi_qrtr_header dh = qh;

		dh.type = GTA4L_WIFI_QRTR_TYPE_DATA;
		dh.size = sizeof(data);
		dh.dst_node = 1u;
		dh.dst_port = 7u;
		length = gta4l_wifi_qrtr_build(out, sizeof(out), &dh, data,
		    sizeof(data));
		CHECK_EQ(length, 40u);
		CHECK_EQ(out[37], 0u);
		CHECK_EQ(out[38], 0u);
		CHECK_EQ(out[39], 0u);
		CHECK_EQ(gta4l_wifi_qrtr_parse(out, length, &qparsed, &payload,
		    &payload_length), GTA4L_WIFI_OK);
		CHECK_EQ(payload_length, 5u);
		CHECK_BYTES(payload, data, sizeof(data));
		CHECK_EQ(gta4l_wifi_qrtr_build(out, 39u, &dh, data,
		    sizeof(data)), 0u);
	}
}

static void
test_qmi_wlfw(void)
{
	uint8_t out[512];
	uint8_t expected_msa_info[25];
	struct gta4l_wifi_qmi_message message;
	struct gta4l_wifi_qmi_builder builder;
	const uint8_t *tlv = NULL;
	uint16_t tlv_length = 0;
	uint16_t remote_error = 0;
	size_t length;

	/* Exact MSA-info request TLV bytes. */
	length = gta4l_wifi_wlfw_msa_info(out, sizeof(out), 0x1234u,
	    GTA4L_WIFI_MSA_BASE, GTA4L_WIFI_MSA_SIZE);
	CHECK_EQ(length, sizeof(expected_msa_info));
	memset(expected_msa_info, 0, sizeof(expected_msa_info));
	expected_msa_info[0] = GTA4L_WIFI_QMI_REQUEST;
	expected_msa_info[1] = 0x34u;
	expected_msa_info[2] = 0x12u;
	expected_msa_info[3] = 0x2du;
	expected_msa_info[4] = 0x00u;
	expected_msa_info[5] = 18u;
	expected_msa_info[6] = 0x00u;
	expected_msa_info[7] = 0x01u;
	expected_msa_info[8] = 8u;
	expected_msa_info[9] = 0x00u;
	put64(expected_msa_info + 10, GTA4L_WIFI_MSA_BASE);
	expected_msa_info[18] = 0x02u;
	expected_msa_info[19] = 4u;
	expected_msa_info[20] = 0x00u;
	put32(expected_msa_info + 21, GTA4L_WIFI_MSA_SIZE);
	CHECK_BYTES(out, expected_msa_info, sizeof(expected_msa_info));
	CHECK_EQ(gta4l_wifi_qmi_parse(out, length, &message), GTA4L_WIFI_OK);
	CHECK_EQ(message.type, GTA4L_WIFI_QMI_REQUEST);
	CHECK_EQ(message.transaction, 0x1234u);
	CHECK_EQ(message.message_id, GTA4L_WIFI_WLFW_MSA_INFO_REQ);
	CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x01u, &tlv, &tlv_length),
	    GTA4L_WIFI_OK);
	CHECK_EQ(tlv_length, 8u);
	CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x02u, &tlv, &tlv_length),
	    GTA4L_WIFI_OK);
	CHECK_EQ(tlv_length, 4u);
	CHECK_EQ(get32(tlv), GTA4L_WIFI_MSA_SIZE);
	CHECK_EQ(gta4l_wifi_wlfw_msa_info(out, sizeof(out), 1u, 0u,
	    GTA4L_WIFI_MSA_SIZE), 0u);
	CHECK_EQ(gta4l_wifi_wlfw_msa_info(out, sizeof(out), 1u,
	    GTA4L_WIFI_MSA_BASE, 0x200000u), 0u);
	CHECK_EQ(gta4l_wifi_wlfw_msa_ready(out, sizeof(out), 9u), 7u);
	CHECK_EQ(out[3], GTA4L_WIFI_WLFW_MSA_READY_REQ);
	CHECK_EQ(get16(out + 5), 0u);

	/* Indication register: selected optional TLVs plus client id. */
	length = gta4l_wifi_wlfw_ind_register(out, sizeof(out), 1u,
	    GTA4L_WIFI_WLFW_CLIENT_ID, 1, 1, 0);
	CHECK_EQ(length, 7u + 4u + 4u + 7u);
	CHECK_EQ(gta4l_wifi_qmi_parse(out, length, &message), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x10u, &tlv, &tlv_length),
	    GTA4L_WIFI_OK);
	CHECK_EQ(tlv_length, 1u);
	CHECK_EQ(tlv[0], 1u);
	CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x13u, &tlv, &tlv_length),
	    GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x14u, &tlv, &tlv_length),
	    GTA4L_WIFI_ABSENT);
	CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x15u, &tlv, &tlv_length),
	    GTA4L_WIFI_OK);
	CHECK_EQ(get32(tlv), GTA4L_WIFI_WLFW_CLIENT_ID);

	/* Host cap is a single u32 TLV 0x10. */
	length = gta4l_wifi_wlfw_host_cap(out, sizeof(out), 2u, 0u);
	CHECK_EQ(length, 7u + 7u);
	CHECK_EQ(gta4l_wifi_qmi_parse(out, length, &message), GTA4L_WIFI_OK);
	CHECK_EQ(message.message_id, GTA4L_WIFI_WLFW_HOST_CAP_REQ);
	CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x10u, &tlv, &tlv_length),
	    GTA4L_WIFI_OK);
	CHECK_EQ(tlv_length, 4u);
	CHECK_EQ(get32(tlv), 0u);

	/* WLAN mode mandatory TLV 0x01 + optional 0x10. */
	length = gta4l_wifi_wlfw_wlan_mode(out, sizeof(out), 3u,
	    GTA4L_WIFI_WLFW_MODE_MISSION, 0, 0u);
	CHECK_EQ(length, 7u + 7u);
	CHECK_EQ(gta4l_wifi_qmi_parse(out, length, &message), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x01u, &tlv, &tlv_length),
	    GTA4L_WIFI_OK);
	CHECK_EQ(tlv_length, 4u);
	CHECK_EQ(get32(tlv), GTA4L_WIFI_WLFW_MODE_MISSION);
	length = gta4l_wifi_wlfw_wlan_mode(out, sizeof(out), 3u,
	    GTA4L_WIFI_WLFW_MODE_OFF, 1, 7u);
	CHECK_EQ(length, 7u + 7u + 4u);
	CHECK_EQ(gta4l_wifi_qmi_parse(out, length, &message), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x10u, &tlv, &tlv_length),
	    GTA4L_WIFI_OK);
	CHECK_EQ(tlv_length, 1u);
	CHECK_EQ(tlv[0], 7u);

	/* BDF download chunk: data TLV has a u16 length prefix. */
	{
		uint8_t data[4] = { 0xde, 0xad, 0xbe, 0xef };

		length = gta4l_wifi_wlfw_bdf_download(out, sizeof(out), 4u,
		    0x12345678u, 2u, data, sizeof(data), 0);
		CHECK(length != 0u);
		CHECK_EQ(gta4l_wifi_qmi_parse(out, length, &message),
		    GTA4L_WIFI_OK);
		CHECK_EQ(message.message_id,
		    GTA4L_WIFI_WLFW_BDF_DOWNLOAD_REQ);
		CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x01u, &tlv,
		    &tlv_length), GTA4L_WIFI_OK);
		CHECK_EQ(tlv[0], 1u);
		CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x10u, &tlv,
		    &tlv_length), GTA4L_WIFI_OK);
		CHECK_EQ(tlv_length, 4u);
		CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x11u, &tlv,
		    &tlv_length), GTA4L_WIFI_OK);
		CHECK_EQ(get32(tlv), 0x12345678u);
		CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x12u, &tlv,
		    &tlv_length), GTA4L_WIFI_OK);
		CHECK_EQ(get32(tlv), 2u);
		CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x13u, &tlv,
		    &tlv_length), GTA4L_WIFI_OK);
		CHECK_EQ(tlv_length, 2u + sizeof(data));
		CHECK_EQ(get16(tlv), sizeof(data));
		CHECK_BYTES(tlv + 2, data, sizeof(data));
		CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x14u, &tlv,
		    &tlv_length), GTA4L_WIFI_OK);
		CHECK_EQ(tlv_length, 1u);
		CHECK_EQ(tlv[0], 0u);
		CHECK_EQ(gta4l_wifi_wlfw_bdf_download(out, sizeof(out), 4u,
		    4u, 0u, data, 4u, 1), length);
		CHECK_EQ(gta4l_wifi_wlfw_bdf_download(out, sizeof(out), 4u,
		    4u, 0u, data, 4u + 6144u, 1), 0u);
	}

	/* WLAN config arrays: 1-byte counts followed by packed LE structs. */
	{
		struct gta4l_wifi_ce_tgt_cfg tgt[2] = {
			{ 0, 0, 1, 2, 3 },
			{ 4, 5, 6, 7, 8 }
		};
		struct gta4l_wifi_ce_svc_cfg svc[1] = { { 9, 10, 11 } };
		struct gta4l_wifi_shadow_reg shadow[1] = { { 0x1234, 0x5678 } };
		uint32_t shadow_v2[1] = { 0x9abcdef0u };
		struct gta4l_wifi_wlan_cfg config;

		memset(&config, 0, sizeof(config));
		config.tgt = tgt;
		config.tgt_count = 2u;
		config.svc = svc;
		config.svc_count = 1u;
		config.shadow = shadow;
		config.shadow_count = 1u;
		config.shadow_v2 = shadow_v2;
		config.shadow_v2_count = 1u;
		length = gta4l_wifi_wlfw_wlan_cfg(out, sizeof(out), 5u,
		    &config);
		CHECK(length != 0u);
		CHECK_EQ(gta4l_wifi_qmi_parse(out, length, &message),
		    GTA4L_WIFI_OK);
		CHECK_EQ(message.message_id, GTA4L_WIFI_WLFW_WLAN_CFG_REQ);
		CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x11u, &tlv,
		    &tlv_length), GTA4L_WIFI_OK);
		CHECK_EQ(tlv_length, 1u + 2u * 20u);
		CHECK_EQ(tlv[0], 2u);
		CHECK_EQ(get32(tlv + 1), 0u);
		CHECK_EQ(get32(tlv + 1 + 16), 3u);
		CHECK_EQ(get32(tlv + 1 + 20 + 12), 7u);
		CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x12u, &tlv,
		    &tlv_length), GTA4L_WIFI_OK);
		CHECK_EQ(tlv_length, 1u + 12u);
		CHECK_EQ(get32(tlv + 1), 9u);
		CHECK_EQ(get32(tlv + 1 + 8), 11u);
		CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x13u, &tlv,
		    &tlv_length), GTA4L_WIFI_OK);
		CHECK_EQ(tlv_length, 1u + 4u);
		CHECK_EQ(get16(tlv + 1), 0x1234u);
		CHECK_EQ(get16(tlv + 3), 0x5678u);
		CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x14u, &tlv,
		    &tlv_length), GTA4L_WIFI_OK);
		CHECK_EQ(tlv_length, 1u + 4u);
		CHECK_EQ(get32(tlv + 1), 0x9abcdef0u);
		config.tgt_count = GTA4L_WIFI_WLFW_MAX_CE + 1u;
		CHECK_EQ(gta4l_wifi_wlfw_wlan_cfg(out, sizeof(out), 5u,
		    &config), 0u);
	}

	/* Capability response parser. */
	{
		struct gta4l_wifi_capability cap;
		uint8_t timestamp[] = "2026-12-20T00:00:00Z";
		uint8_t build_id[] = "WCN3990-test";

		gta4l_wifi_qmi_begin(&builder, out, sizeof(out),
		    GTA4L_WIFI_QMI_RESPONSE, 0x22u,
		    GTA4L_WIFI_WLFW_CAP_REQ);
		{
			uint8_t zero[4] = { 0, 0, 0, 0 };
			uint8_t chip[8];
			uint8_t fwver[4 + 1 + sizeof(timestamp) - 1u];

			gta4l_wifi_qmi_add_tlv(&builder, 0x02u, zero, 4u);
			put32(chip, 0x320u);
			put32(chip + 4, 0x67u);
			gta4l_wifi_qmi_add_tlv(&builder, 0x10u, chip, 8u);
			put32(chip, 0x42u);
			gta4l_wifi_qmi_add_tlv(&builder, 0x11u, chip, 4u);
			put32(chip, 0x123u);
			gta4l_wifi_qmi_add_tlv(&builder, 0x12u, chip, 4u);
			put32(fwver, 0x01020304u);
			fwver[4] = (uint8_t)(sizeof(timestamp) - 1u);
			memcpy(fwver + 5, timestamp, sizeof(timestamp) - 1u);
			gta4l_wifi_qmi_add_tlv(&builder, 0x13u, fwver,
			    sizeof(fwver));
			gta4l_wifi_qmi_add_tlv(&builder, 0x14u, build_id,
			    sizeof(build_id) - 1u);
			gta4l_wifi_qmi_add_u8(&builder, 0x15u, 2u);
		}
		length = gta4l_wifi_qmi_finish(&builder);
		CHECK(length != 0u);
		CHECK_EQ(gta4l_wifi_qmi_parse(out, length, &message),
		    GTA4L_WIFI_OK);
		CHECK_EQ(gta4l_wifi_wlfw_parse_cap(&message, &cap),
		    GTA4L_WIFI_OK);
		CHECK(cap.chip_info_valid && cap.board_info_valid &&
		    cap.soc_info_valid && cap.fw_version_valid &&
		    cap.fw_build_id_valid && cap.num_macs_valid);
		CHECK_EQ(cap.chip_id, 0x320u);
		CHECK_EQ(cap.chip_family, 0x67u);
		CHECK_EQ(cap.board_id, 0x42u);
		CHECK_EQ(cap.soc_id, 0x123u);
		CHECK_EQ(cap.fw_version, 0x01020304u);
		CHECK_EQ(strcmp(cap.fw_build_timestamp, "2026-12-20T00:00:00Z"),
		    0);
		CHECK_EQ(strcmp(cap.fw_build_id, "WCN3990-test"), 0);
		CHECK_EQ(cap.num_macs, 2u);
		CHECK_EQ(gta4l_wifi_qmi_response(&message, 0x22u,
		    GTA4L_WIFI_WLFW_CAP_REQ, &remote_error), GTA4L_WIFI_OK);
		CHECK_EQ(remote_error, 0u);
		CHECK_EQ(gta4l_wifi_qmi_response(&message, 0x23u,
		    GTA4L_WIFI_WLFW_CAP_REQ, &remote_error),
		    GTA4L_WIFI_FORMAT);
	}

	/* QMI response errors map to REMOTE and malformed results fail. */
	{
		uint8_t response[4] = { 1, 0, 9, 0 };

		gta4l_wifi_qmi_begin(&builder, out, sizeof(out),
		    GTA4L_WIFI_QMI_RESPONSE, 0x33u, 0x20u);
		gta4l_wifi_qmi_add_tlv(&builder, 0x02u, response, 4u);
		gta4l_wifi_qmi_add_tlv(&builder, 0x10u, (const uint8_t *)"x",
		    1u);
		length = gta4l_wifi_qmi_finish(&builder);
		CHECK_EQ(gta4l_wifi_qmi_parse(out, length, &message),
		    GTA4L_WIFI_OK);
		CHECK_EQ(gta4l_wifi_qmi_response(&message, 0x33u, 0x20u,
		    &remote_error), GTA4L_WIFI_REMOTE);
		CHECK_EQ(remote_error, 9u);
		out[0] = 7u;
		CHECK_EQ(gta4l_wifi_qmi_parse(out, length, &message),
		    GTA4L_WIFI_FORMAT);
	}
}

static void
test_wlfw_state(void)
{
	struct gta4l_wifi_wlfw_state state;
	uint8_t out[64];

	gta4l_wifi_wlfw_state_init(&state);
	CHECK_EQ(gta4l_wifi_wlfw_next_request(&state), 0u);
	CHECK_EQ(gta4l_wifi_wlfw_event(&state,
	    GTA4L_WIFI_WLFW_EV_SERVER_ARRIVE), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_wlfw_next_request(&state),
	    GTA4L_WIFI_WLFW_IND_REGISTER_REQ);
	CHECK_EQ(gta4l_wifi_wlfw_event(&state,
	    GTA4L_WIFI_WLFW_EV_REGISTER_DONE), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_wlfw_next_request(&state),
	    GTA4L_WIFI_WLFW_HOST_CAP_REQ);
	CHECK_EQ(gta4l_wifi_wlfw_event(&state,
	    GTA4L_WIFI_WLFW_EV_HOST_CAP_DONE), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_wlfw_next_request(&state),
	    GTA4L_WIFI_WLFW_MSA_INFO_REQ);
	CHECK_EQ(gta4l_wifi_wlfw_event(&state,
	    GTA4L_WIFI_WLFW_EV_MSA_INFO_DONE), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_wlfw_next_request(&state),
	    GTA4L_WIFI_WLFW_MSA_READY_REQ);
	CHECK_EQ(gta4l_wifi_wlfw_event(&state,
	    GTA4L_WIFI_WLFW_EV_MSA_READY_DONE), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_wlfw_next_request(&state),
	    GTA4L_WIFI_WLFW_CAP_REQ);
	CHECK_EQ(gta4l_wifi_wlfw_event(&state,
	    GTA4L_WIFI_WLFW_EV_CAP_DONE), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_wlfw_next_request(&state), 0u);
	CHECK_EQ(gta4l_wifi_wlfw_event(&state,
	    GTA4L_WIFI_WLFW_EV_MSA_READY_IND), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_wlfw_next_request(&state),
	    GTA4L_WIFI_WLFW_BDF_DOWNLOAD_REQ);
	CHECK_EQ(gta4l_wifi_wlfw_event(&state,
	    GTA4L_WIFI_WLFW_EV_BDF_DONE), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_wlfw_next_request(&state),
	    GTA4L_WIFI_WLFW_CAL_REPORT_REQ);
	CHECK_EQ(gta4l_wifi_wlfw_event(&state,
	    GTA4L_WIFI_WLFW_EV_CAL_DONE), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_wlfw_next_request(&state), 0u);
	CHECK_EQ(gta4l_wifi_wlfw_event(&state,
	    GTA4L_WIFI_WLFW_EV_FW_READY_IND), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_wlfw_next_request(&state),
	    GTA4L_WIFI_WLFW_WLAN_CFG_REQ);
	CHECK_EQ(gta4l_wifi_wlfw_event(&state,
	    GTA4L_WIFI_WLFW_EV_WLAN_CFG_DONE), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_wlfw_next_request(&state),
	    GTA4L_WIFI_WLFW_WLAN_MODE_REQ);
	CHECK_EQ(gta4l_wifi_wlfw_event(&state,
	    GTA4L_WIFI_WLFW_EV_WLAN_MODE_DONE), GTA4L_WIFI_OK);
	CHECK_EQ(state.phase, GTA4L_WIFI_WLFW_PHASE_READY);
	CHECK_EQ(gta4l_wifi_wlfw_next_request(&state), 0u);

	/* Optional host-cap skip and out-of-order failure. */
	gta4l_wifi_wlfw_state_init(&state);
	CHECK_EQ(gta4l_wifi_wlfw_event(&state,
	    GTA4L_WIFI_WLFW_EV_SERVER_ARRIVE), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_wlfw_event(&state,
	    GTA4L_WIFI_WLFW_EV_REGISTER_DONE), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_wlfw_event(&state,
	    GTA4L_WIFI_WLFW_EV_SKIP_HOST_CAP), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_wlfw_next_request(&state),
	    GTA4L_WIFI_WLFW_MSA_INFO_REQ);
	CHECK_EQ(gta4l_wifi_wlfw_event(&state,
	    GTA4L_WIFI_WLFW_EV_FW_READY_IND), GTA4L_WIFI_FORMAT);
	CHECK_EQ(state.failed, 1u);
	CHECK_EQ(gta4l_wifi_wlfw_next_request(&state), 0u);
	CHECK_EQ(gta4l_wifi_wlfw_event(&state,
	    GTA4L_WIFI_WLFW_EV_REGISTER_DONE), GTA4L_WIFI_FORMAT);
	CHECK_EQ(gta4l_wifi_wlfw_wlan_mode(out, sizeof(out), 0u, 0u, 0, 0u),
	    7u + 7u);
}

static void
test_smmu(void)
{
	struct gta4l_wifi_smmu_tables tables;
	uint64_t l3_pa[GTA4L_WIFI_SMMU_L3_PAGES] = {
		0x102000u, 0x103000u, 0x104000u, 0x105000u
	};
	uint64_t pa = 0;
	uint64_t pte;

	CHECK_EQ(gta4l_wifi_smmu_init(&tables, 0x100000u, 0x101000u,
	    l3_pa), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_smmu_translate(&tables, 0xa0000000u, &pa),
	    GTA4L_WIFI_ABSENT);
	CHECK_EQ(gta4l_wifi_smmu_map(&tables, 0xa0000000u, 0x20000000u,
	    0x2000u, GTA4L_WIFI_SMMU_DEFAULT_ATTR), GTA4L_WIFI_OK);
	CHECK_EQ(tables.l1[2u],
	    0x101000u | GTA4L_WIFI_SMMU_TABLE_DESCRIPTOR);
	CHECK_EQ(tables.l2[0x100u],
	    0x102000u | GTA4L_WIFI_SMMU_TABLE_DESCRIPTOR);
	pte = tables.l3[0][0];
	CHECK_EQ(pte & GTA4L_WIFI_SMMU_PTE_ADDR_MASK, 0x20000000u);
	CHECK((pte & GTA4L_WIFI_SMMU_PTE_VALID) != 0u);
	CHECK((pte & GTA4L_WIFI_SMMU_PTE_TABLE_OR_PAGE) != 0u);
	CHECK((pte & GTA4L_WIFI_SMMU_PTE_AF) != 0u);
	CHECK((pte & GTA4L_WIFI_SMMU_PTE_SH_INNER) ==
	    GTA4L_WIFI_SMMU_PTE_SH_INNER);
	CHECK((pte & GTA4L_WIFI_SMMU_PTE_PXN) != 0u);
	CHECK((pte & GTA4L_WIFI_SMMU_PTE_UXN) != 0u);
	CHECK((pte & GTA4L_WIFI_SMMU_PTE_NG) != 0u);
	CHECK((pte & GTA4L_WIFI_SMMU_PTE_AP_UNPRIV) != 0u);
	CHECK_EQ(pte & (0x7ull << 2), 0u);
	CHECK_EQ(tables.l3[0][1] & GTA4L_WIFI_SMMU_PTE_ADDR_MASK,
	    0x20001000u);
	CHECK_EQ(gta4l_wifi_smmu_translate(&tables, 0xa0000000u, &pa),
	    GTA4L_WIFI_OK);
	CHECK_EQ(pa, 0x20000000u);
	CHECK_EQ(gta4l_wifi_smmu_translate(&tables, 0xa0001abc, &pa),
	    GTA4L_WIFI_OK);
	CHECK_EQ(pa, 0x20001abcu);
	CHECK_EQ(gta4l_wifi_smmu_translate(&tables, 0xa0002000u, &pa),
	    GTA4L_WIFI_ABSENT);

	/* Cross a 2 MiB boundary and use the last L3 page. */
	CHECK_EQ(gta4l_wifi_smmu_map(&tables, 0xa01ff000u, 0x30000000u,
	    0x2000u, 2u), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_smmu_translate(&tables, 0xa01ff000u, &pa),
	    GTA4L_WIFI_OK);
	CHECK_EQ(pa, 0x30000000u);
	CHECK_EQ(gta4l_wifi_smmu_translate(&tables, 0xa0200000u, &pa),
	    GTA4L_WIFI_OK);
	CHECK_EQ(pa, 0x30001000u);
	CHECK_EQ(tables.l2[0x100u],
	    0x102000u | GTA4L_WIFI_SMMU_TABLE_DESCRIPTOR);
	CHECK_EQ(tables.l2[0x101u],
	    0x103000u | GTA4L_WIFI_SMMU_TABLE_DESCRIPTOR);
	CHECK_EQ(tables.l3[0][0x1ff], 0x30000000u |
	    (GTA4L_WIFI_SMMU_PTE_VALID | GTA4L_WIFI_SMMU_PTE_TABLE_OR_PAGE |
	    GTA4L_WIFI_SMMU_PTE_AF | GTA4L_WIFI_SMMU_PTE_SH_INNER |
	    GTA4L_WIFI_SMMU_PTE_NG | GTA4L_WIFI_SMMU_PTE_AP_UNPRIV |
	    GTA4L_WIFI_SMMU_PTE_PXN | GTA4L_WIFI_SMMU_PTE_UXN |
	    (2ull << 2)));
	CHECK_EQ(tables.l3[1][0] & GTA4L_WIFI_SMMU_PTE_ADDR_MASK,
	    0x30001000u);
	CHECK_EQ(gta4l_wifi_smmu_map(&tables, 0xa07ff000u, 0x40000000u,
	    0x1000u, 0u), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_smmu_translate(&tables, 0xa07ff000u, &pa),
	    GTA4L_WIFI_OK);
	CHECK_EQ(pa, 0x40000000u);

	/* Parameter validation. */
	CHECK_EQ(gta4l_wifi_smmu_map(&tables, 0x9ff00000u, 0x20000000u,
	    0x1000u, 0u), GTA4L_WIFI_FORMAT);
	CHECK_EQ(gta4l_wifi_smmu_map(&tables, 0xa0000000u, 0x20000000u,
	    0u, 0u), GTA4L_WIFI_FORMAT);
	CHECK_EQ(gta4l_wifi_smmu_map(&tables, 0xa0000000u, 0x20000000u,
	    0x1001u, 0u), GTA4L_WIFI_FORMAT);
	CHECK_EQ(gta4l_wifi_smmu_map(&tables, 0xa0000000u, 0x20000001u,
	    0x1000u, 0u), GTA4L_WIFI_FORMAT);
	CHECK_EQ(gta4l_wifi_smmu_map(&tables, 0xa0000000u, 0x20000000u,
	    0x1000u, 8u), GTA4L_WIFI_FORMAT);
	CHECK_EQ(gta4l_wifi_smmu_map(&tables, 0xa0000000u, 0x20000000u,
	    0x00801000u, 0u), GTA4L_WIFI_FORMAT);
	CHECK_EQ(gta4l_wifi_smmu_map(&tables, 0xa07ff000u, 0x20000000u,
	    0x2000u, 0u), GTA4L_WIFI_FORMAT);
	CHECK_EQ(gta4l_wifi_smmu_map(&tables, 0xa0000000u,
	    0x0001000000000000ull, 0x1000u, 0u), GTA4L_WIFI_FORMAT);
	CHECK_EQ(gta4l_wifi_smmu_translate(&tables, 0x9ffff000u, &pa),
	    GTA4L_WIFI_BOUNDS);
	CHECK_EQ(gta4l_wifi_smmu_init(&tables, 0x100000u, 0x100000u, l3_pa),
	    GTA4L_WIFI_FORMAT);
	CHECK_EQ(gta4l_wifi_smmu_init(&tables, 0x100001u, 0x101000u, l3_pa),
	    GTA4L_WIFI_FORMAT);
	CHECK_EQ(gta4l_wifi_smmu_init(&tables, 0u, 0x101000u, l3_pa),
	    GTA4L_WIFI_FORMAT);
}

static void
test_sha_and_pins(void)
{
	static const uint8_t empty_digest[32] = {
		0xe3, 0xb0, 0xc4, 0x42, 0x98, 0xfc, 0x1c, 0x14,
		0x9a, 0xfb, 0xf4, 0xc8, 0x99, 0x6f, 0xb9, 0x24,
		0x27, 0xae, 0x41, 0xe4, 0x64, 0x9b, 0x93, 0x4c,
		0xa4, 0x95, 0x99, 0x1b, 0x78, 0x52, 0xb8, 0x55
	};
	static const uint8_t abc_digest[32] = {
		0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea,
		0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
		0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c,
		0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad
	};
	uint8_t digest[32];
	uint8_t small[130];
	struct gta4l_wifi_sha256_ctx ctx;
	struct gta4l_wifi_firmware_pin pin;
	const struct gta4l_wifi_firmware_pin *found;
	unsigned int i;

	gta4l_wifi_sha256(NULL, 0u, digest);
	CHECK_BYTES(digest, empty_digest, 32u);
	gta4l_wifi_sha256((const uint8_t *)"abc", 3u, digest);
	CHECK_BYTES(digest, abc_digest, 32u);

	/* Incremental one-byte updates across block boundaries. */
	for (i = 0; i < sizeof(small); i++) {
		small[i] = (uint8_t)(i * 37u + 11u);
	}
	gta4l_wifi_sha256_init(&ctx);
	for (i = 0; i < sizeof(small); i++) {
		gta4l_wifi_sha256_update(&ctx, &small[i], 1u);
	}
	gta4l_wifi_sha256_final(&ctx, digest);
	{
		uint8_t reference[32];

		gta4l_wifi_sha256(small, sizeof(small), reference);
		CHECK_BYTES(digest, reference, 32u);
	}

	CHECK_EQ(gta4l_wifi_firmware_pin_count, 12u);
	CHECK(gta4l_wifi_firmware_pin_find("WLANMDSP.MBN") != NULL);
	CHECK(gta4l_wifi_firmware_pin_find("Bdwlan.Bin") != NULL);
	CHECK(gta4l_wifi_firmware_pin_find("modemuw.jsn") != NULL);
	CHECK(gta4l_wifi_firmware_pin_find("modemr.jsn") != NULL);
	CHECK(gta4l_wifi_firmware_pin_find("modemuw.jsn2") == NULL);
	CHECK(gta4l_wifi_firmware_pin_find(NULL) == NULL);
	found = gta4l_wifi_firmware_pin_find(
	    "modem_pr/mcfg/configs/mcfg_sw/mbn_sw.txt");
	CHECK(found != NULL && found->bytes == 94u);
	found = gta4l_wifi_firmware_pin_find("wlanmdsp.mbn");
	CHECK(found != NULL);
	CHECK_EQ(found->bytes, 3834560u);
	CHECK_EQ(found->sha256[0], 0xaau);
	CHECK_EQ(found->sha256[31], 0x9du);

	/* Synthetic pin verification path. */
	memset(&pin, 0, sizeof(pin));
	pin.name = "synthetic";
	pin.bytes = 3u;
	gta4l_wifi_sha256((const uint8_t *)"abc", 3u, pin.sha256);
	CHECK_EQ(gta4l_wifi_firmware_verify((const uint8_t *)"abc", 3u, &pin),
	    GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_firmware_verify((const uint8_t *)"abd", 3u, &pin),
	    GTA4L_WIFI_MISMATCH);
	CHECK_EQ(gta4l_wifi_firmware_verify((const uint8_t *)"ab", 2u, &pin),
	    GTA4L_WIFI_MISMATCH);
	CHECK_EQ(gta4l_wifi_firmware_verify(NULL, 0u, &pin),
	    GTA4L_WIFI_MISMATCH);
	CHECK_EQ(gta4l_wifi_firmware_verify((const uint8_t *)"abc", 3u, NULL),
	    GTA4L_WIFI_FORMAT);
}

/* ---- W1 probe helpers ------------------------------------------------- */
static void
test_scm_pas(void)
{
	struct gta4l_wifi_scm_call call;

	CHECK_EQ(gta4l_wifi_scm_function(GTA4L_WIFI_SCM_OWNER_SIP,
	    GTA4L_WIFI_SCM_SVC_INFO, GTA4L_WIFI_SCM_INFO_IS_CALL_AVAIL, 1),
	    0xc2000601ull);
	CHECK_EQ(gta4l_wifi_scm_function(GTA4L_WIFI_SCM_OWNER_SIP,
	    GTA4L_WIFI_SCM_SVC_PIL, GTA4L_WIFI_SCM_PAS_IS_SUPPORTED, 0),
	    0x42000207ull);
	CHECK_EQ(gta4l_wifi_scm_function(GTA4L_WIFI_SCM_OWNER_SIP,
	    GTA4L_WIFI_SCM_SVC_PIL, GTA4L_WIFI_SCM_PAS_AUTH_AND_RESET, 0),
	    0x42000205ull);
	CHECK_EQ(gta4l_wifi_scm_function(GTA4L_WIFI_SCM_OWNER_SIP,
	    GTA4L_WIFI_SCM_SVC_MP, GTA4L_WIFI_SCM_MP_SHM_BRIDGE_ENABLE, 0),
	    0x42000c1cull);
	CHECK_EQ(gta4l_wifi_scm_function(0x3fu, 0x1ffu, 0x1ffu, 0),
	    0x7f00ffffull);

	memset(&call, 0xaa, sizeof(call));
	gta4l_wifi_scm_is_call_available(GTA4L_WIFI_SCM_SVC_PIL,
	    GTA4L_WIFI_SCM_PAS_IS_SUPPORTED, &call);
	CHECK_EQ(call.function, 0xc2000601ull);
	CHECK_EQ(call.arginfo, 1u);
	CHECK_EQ(call.args[0], 0x02000207ull);
	CHECK_EQ(call.args[1], 0u);
	CHECK_EQ(call.args[2], 0u);
	CHECK_EQ(call.args[3], 0u);

	memset(&call, 0xaa, sizeof(call));
	gta4l_wifi_scm_pas_supported(GTA4L_WIFI_MPSS_PAS_ID, &call);
	CHECK_EQ(call.function, 0x42000207ull);
	CHECK_EQ(call.arginfo, 1u);
	CHECK_EQ(call.args[0], 4u);
	CHECK_EQ(call.args[1], 0u);
	CHECK_EQ(call.args[2], 0u);
	CHECK_EQ(call.args[3], 0u);

	CHECK_EQ(gta4l_wifi_scm_result_supported(0, 1u), 1);
	CHECK_EQ(gta4l_wifi_scm_result_supported(0, 0u), 0);
	CHECK_EQ(gta4l_wifi_scm_result_supported(GTA4L_WIFI_SCM_BUSY, 1u), 0);
	CHECK_EQ(gta4l_wifi_scm_result_supported(
	    GTA4L_WIFI_SCM_INTERRUPTED, 1u), 0);
	gta4l_wifi_scm_is_call_available(0u, 0u, NULL);
	gta4l_wifi_scm_pas_supported(0u, NULL);
}

static void
test_glink_descriptor(void)
{
	uint8_t raw[16];
	struct gta4l_wifi_glink_descriptor descriptor;

	put32(raw + 0, 0x10u);
	put32(raw + 4, 0x20u);
	put32(raw + 8, 0x30u);
	put32(raw + 12, 0x40u);
	CHECK_EQ(gta4l_wifi_glink_descriptor_parse(raw, sizeof(raw),
	    0x100u, 0x200u, &descriptor), GTA4L_WIFI_OK);
	CHECK_EQ(descriptor.tx_tail, 0x10u);
	CHECK_EQ(descriptor.tx_head, 0x20u);
	CHECK_EQ(descriptor.rx_tail, 0x30u);
	CHECK_EQ(descriptor.rx_head, 0x40u);
	CHECK_EQ(descriptor.bounded, 1u);
	CHECK_EQ(gta4l_wifi_glink_descriptor_parse(raw, sizeof(raw),
	    0x10u, 0x200u, &descriptor), GTA4L_WIFI_OK);
	CHECK_EQ(descriptor.bounded, 0u);
	CHECK_EQ(gta4l_wifi_glink_descriptor_parse(raw, sizeof(raw),
	    0u, 0x200u, &descriptor), GTA4L_WIFI_OK);
	CHECK_EQ(descriptor.bounded, 0u);
	CHECK_EQ(gta4l_wifi_glink_descriptor_parse(raw, 15u,
	    0x100u, 0x200u, &descriptor), GTA4L_WIFI_FORMAT);
	CHECK_EQ(gta4l_wifi_glink_descriptor_parse(NULL, sizeof(raw),
	    0x100u, 0x200u, &descriptor), GTA4L_WIFI_FORMAT);
	CHECK_EQ(gta4l_wifi_glink_descriptor_parse(raw, sizeof(raw),
	    0x100u, 0x200u, NULL), GTA4L_WIFI_FORMAT);
	/* Reset with zero descriptor is readable but not bounded. */
	memset(raw, 0, sizeof(raw));
	CHECK_EQ(gta4l_wifi_glink_descriptor_parse(raw, sizeof(raw),
	    0x100u, 0x200u, &descriptor), GTA4L_WIFI_OK);
	CHECK_EQ(descriptor.bounded, 1u);
}

static void
test_smmu_scan(void)
{
	uint32_t smr[50];
	uint32_t s2cr[50];
	struct gta4l_wifi_smmu_scan scan;
	uint32_t i;

	/* SM-T505N apps_smmu header captured by the USB audit. */
	CHECK_EQ(gta4l_wifi_smmu_scan_init(&scan, 0x00250406u, 0x4c017e32u,
	    0x50000030u, 0x00005111u), GTA4L_WIFI_OK);
	CHECK_EQ(scan.nsmrg, 50u);
	CHECK_EQ(scan.numcb, 48u);
	CHECK_EQ(scan.pgshift, 12u);
	CHECK_EQ(scan.numpage, 64u);
	CHECK_EQ(scan.gr1_offset, 0x1000u);
	CHECK_EQ(scan.layout_valid, 1u);
	CHECK_EQ(gta4l_wifi_smmu_scan_cb_base(&scan, 1u), 0x41000u);
	CHECK_EQ(gta4l_wifi_smmu_scan_cb_base(&scan, 47u), 0x6f000u);
	CHECK_EQ(gta4l_wifi_smmu_scan_cb_base(&scan, 48u), 0u);

	CHECK_EQ(gta4l_wifi_smmu_smr_matches(0x80000120u, 0x0120u), 1);
	CHECK_EQ(gta4l_wifi_smmu_smr_matches(0x80000120u, 0x0121u), 0);
	CHECK_EQ(gta4l_wifi_smmu_smr_matches(0x800101a0u, 0x01a0u), 1);
	CHECK_EQ(gta4l_wifi_smmu_smr_matches(0x800101a0u, 0x01a1u), 1);
	CHECK_EQ(gta4l_wifi_smmu_smr_matches(0x800101a0u, 0x01a2u), 0);
	CHECK_EQ(gta4l_wifi_smmu_smr_matches(0x000001a0u, 0x01a0u), 0);

	for (i = 0; i < 50u; i++) {
		smr[i] = 0u;
		s2cr[i] = 0u;
	}
	smr[0] = 0x80000120u; /* pre-existing USB stream -> CB1 */
	s2cr[0] = 0x00000001u;
	smr[1] = 0x80000240u;
	s2cr[1] = 0x00000002u;
	smr[2] = 0x800101a0u; /* pre-existing WLAN SID/mask -> CB5 bypass */
	s2cr[2] = 0x00010005u;
	for (i = 0; i < 50u; i++) {
		gta4l_wifi_smmu_scan_smr(&scan, i, smr[i], s2cr[i]);
	}
	gta4l_wifi_smmu_scan_cb(&scan, 0u, 0x00010000u, 0u,
	    GTA4L_WIFI_SMMU_SCTLR_M);
	gta4l_wifi_smmu_scan_cb(&scan, 2u, 0x00000000u, 0u, 0u);
	gta4l_wifi_smmu_scan_cb(&scan, 3u, 0x00010000u, 0u, 0u);
	gta4l_wifi_smmu_scan_cb(&scan, 4u, 0x00000000u, 0u,
	    GTA4L_WIFI_SMMU_SCTLR_M);
	gta4l_wifi_smmu_scan_finish(&scan);
	CHECK_EQ(scan.valid_smrs, 3u);
	CHECK_EQ(scan.matching_smrs, 1u);
	CHECK_EQ(scan.match_index, 2u);
	CHECK_EQ(scan.match_smr, 0x800101a0u);
	CHECK_EQ(scan.match_s2cr, 0x00010005u);
	CHECK_EQ(scan.match_type, GTA4L_WIFI_SMMU_TYPE_BYPASS);
	CHECK_EQ(scan.match_cb, 5u);
	CHECK_EQ(scan.free_smr, 3);
	CHECK_EQ(scan.free_smr_s2cr, 0u);
	CHECK(scan.cb_used[0] & (1u << 1));
	CHECK(scan.cb_used[0] & (1u << 2));
	CHECK(!(scan.cb_used[0] & (1u << 0)));
	CHECK(scan.cb_busy[0] & (1u << 0));
	CHECK(scan.cb_busy[0] & (1u << 3));
	CHECK(scan.cb_busy[0] & (1u << 4));
	CHECK(!(scan.cb_busy[0] & (1u << 2)));
	/* CB0 busy, CB1 used, CB2 used, CB3 busy, CB4 busy -> CB5 free
	 * (the matching S2CR is bypass so it does not reserve CB5). */
	CHECK_EQ(scan.free_cb, 5);
	CHECK_EQ(scan.cb_scanned, 4u);

	/* No existing match: CB0 free, first unused SMR is index 0. */
	CHECK_EQ(gta4l_wifi_smmu_scan_init(&scan, 0u, 0x00000002u, 0x50000002u,
	    0u), GTA4L_WIFI_OK);
	CHECK_EQ(scan.nsmrg, 2u);
	CHECK_EQ(scan.numcb, 2u);
	gta4l_wifi_smmu_scan_smr(&scan, 0u, 0u, 0u);
	gta4l_wifi_smmu_scan_smr(&scan, 1u, 0x80000120u, 0x00010000u);
	gta4l_wifi_smmu_scan_cb(&scan, 0u, 0u, 0u, 0u);
	gta4l_wifi_smmu_scan_cb(&scan, 1u, 0u, 0u,
	    GTA4L_WIFI_SMMU_SCTLR_M);
	gta4l_wifi_smmu_scan_finish(&scan);
	CHECK_EQ(scan.valid_smrs, 1u);
	CHECK_EQ(scan.matching_smrs, 0u);
	CHECK_EQ(scan.free_smr, 0);
	CHECK_EQ(scan.free_cb, 0);

	/* All SMRs valid and all CBs busy leaves no free slot. */
	CHECK_EQ(gta4l_wifi_smmu_scan_init(&scan, 0u, 0x00000001u, 0x50000001u,
	    0u), GTA4L_WIFI_OK);
	gta4l_wifi_smmu_scan_smr(&scan, 0u, 0x80000120u, 0u);
	gta4l_wifi_smmu_scan_cb(&scan, 0u, 0x00010000u, 0u, 0u);
	gta4l_wifi_smmu_scan_finish(&scan);
	CHECK_EQ(scan.free_smr, -1);
	CHECK_EQ(scan.free_cb, -1);

	/* Out-of-range numcb or context-bank layout is rejected. */
	CHECK_EQ(gta4l_wifi_smmu_scan_init(&scan, 0u, 0x4c017e32u, 0x500000ffu,
	    0u), GTA4L_WIFI_OK);
	CHECK_EQ(scan.layout_valid, 0u);
	CHECK_EQ(scan.free_cb, -1);
	CHECK_EQ(gta4l_wifi_smmu_scan_init(&scan, 0u, 0x4c017e32u, 0x50000030u,
	    0u), GTA4L_WIFI_OK);
	CHECK_EQ(scan.layout_valid, 1u);
	CHECK_EQ(gta4l_wifi_smmu_scan_init(&scan, 0u, 0x4c017e32u, 0x70000030u,
	    0u), GTA4L_WIFI_OK);
	CHECK_EQ(scan.layout_valid, 0u);
	CHECK_EQ(gta4l_wifi_smmu_scan_init(&scan, 0u, 0x4c017e32u, 0x80000030u,
	    0u), GTA4L_WIFI_OK);
	CHECK_EQ(scan.pgshift, 16u);
	CHECK_EQ(scan.layout_valid, 0u);
	CHECK_EQ(gta4l_wifi_smmu_scan_init(NULL, 0u, 0u, 0u, 0u),
	    GTA4L_WIFI_FORMAT);
	/* Index bounds and null scans do not write. */
	CHECK_EQ(gta4l_wifi_smmu_scan_init(&scan, 0u, 1u, 0x50000001u, 0u),
	    GTA4L_WIFI_OK);
	gta4l_wifi_smmu_scan_smr(&scan, 1u, 0x80000120u, 0u);
	gta4l_wifi_smmu_scan_cb(&scan, 1u, 0u, 0u, 0u);
	CHECK_EQ(scan.valid_smrs, 0u);
	CHECK_EQ(scan.cb_scanned, 0u);
	gta4l_wifi_smmu_scan_smr(NULL, 0u, 0u, 0u);
	gta4l_wifi_smmu_scan_cb(NULL, 0u, 0u, 0u, 0u);
	gta4l_wifi_smmu_scan_finish(NULL);
	CHECK_EQ(gta4l_wifi_smmu_scan_cb_base(NULL, 0u), 0u);
}

static uint32_t
fuzz_next(uint32_t *state)
{
	uint32_t value = *state;

	value ^= value << 13;
	value ^= value >> 17;
	value ^= value << 5;
	*state = value;
	return value;
}

/* ---- W2 GPT / FAT / MDT / RPM / PAS / SMEM tests ---------------------- */
static uint32_t
test_crc32(const uint8_t *data, size_t length)
{
	uint32_t crc = 0xffffffffu;
	size_t i;
	unsigned int bit;

	for (i = 0; i < length; i++) {
		crc ^= data[i];
		for (bit = 0; bit < 8u; bit++) {
			crc = (crc & 1u) ?
			    ((crc >> 1) ^ 0xedb88320u) : (crc >> 1);
		}
	}
	return crc ^ 0xffffffffu;
}

struct test_block_disk {
	uint8_t *data;
	uint64_t bytes;
	int fail;
};

static int
test_disk_read(void *context, uint64_t offset, void *destination,
    uint32_t bytes)
{
	struct test_block_disk *disk = context;

	if (disk->fail || destination == NULL || offset > disk->bytes ||
	    bytes > disk->bytes - offset) {
		return 1;
	}
	memcpy(destination, disk->data + offset, bytes);
	return 0;
}

static void
test_gpt_sector(uint8_t *disk, const char *name, uint64_t first,
    uint64_t last, uint32_t entries_lba, uint32_t count,
    uint32_t entry_size, int corrupt)
{
	uint32_t entries_bytes = count * entry_size;
	uint8_t *header = disk + 512;
	uint8_t *entries = disk + (uint64_t)entries_lba * 512u;
	size_t i;

	memset(disk + 512, 0, 512u + entries_bytes);
	memcpy(header, "EFI PART", 8u);
	put32(header + 8, 0x00010000u);
	put32(header + 12, 92u);
	put64(header + 24, 1u);
	put64(header + 32, 0xffffffffffffffffull);
	put64(header + 40, 34u);
	put64(header + 72, entries_lba);
	put32(header + 80, count);
	put32(header + 84, entry_size);
	if (name != NULL) {
		memset(entries + 0, 0x11, 16u);
		put64(entries + 32, first);
		put64(entries + 40, last);
		for (i = 0; name[i] != '\0' && i < 35u; i++) {
			entries[56u + i * 2u] = (uint8_t)name[i];
		}
	}
	put32(header + 88, test_crc32(entries, entries_bytes));
	if (corrupt) {
		header[16] ^= 0xffu;
	} else {
		put32(header + 16, test_crc32(header, 92u));
	}
}

static void
test_fat_dirent(uint8_t *p, const char name[11], uint8_t attr,
    uint32_t cluster, uint32_t bytes)
{
	memcpy(p, name, 11u);
	p[11] = attr;
	put16(p + 20, (uint16_t)(cluster >> 16));
	put16(p + 26, (uint16_t)cluster);
	put32(p + 28, bytes);
}

static void
test_gpt_fat16(void)
{
	const uint32_t partition_sector = 16u;
	const uint32_t total_sectors = 5042u;
	const uint32_t data_start = 42u;
	const uint32_t disk_bytes = (partition_sector + total_sectors) * 512u;
	uint8_t *disk = calloc(1u, disk_bytes);
	uint8_t *part = disk + partition_sector * 512u;
	uint8_t *fat = part + 512u;
	uint8_t *root = part + 41u * 512u;
	uint8_t content[700];
	uint8_t small[17];
	uint8_t deep[4] = { 0xde, 0xad, 0xbe, 0xef };
	uint8_t output[700];
	uint8_t deep_output[4];
	uint8_t *scratch = calloc(1u, disk_bytes);
	struct test_block_disk backing;
	struct gta4l_wifi_block_io io;
	struct gta4l_wifi_gpt_partition gpt;
	struct gta4l_wifi_fat_fs fs;
	struct gta4l_wifi_fat_file file;
	struct gta4l_wifi_firmware_pin pin;
	uint32_t out_bytes = 0u;
	uint32_t i;

	CHECK(disk != NULL && scratch != NULL);
	CHECK_BYTES(disk, scratch, disk_bytes);
	test_gpt_sector(disk, "modem", partition_sector,
	    partition_sector + total_sectors - 1u, 2u, 8u, 128u, 0);
	backing.data = disk;
	backing.bytes = disk_bytes;
	backing.fail = 0;
	io.context = &backing;
	io.bytes = disk_bytes;
	io.read = test_disk_read;
	CHECK_EQ(gta4l_wifi_gpt_find(&io, "modem", &gpt), GTA4L_WIFI_OK);
	CHECK_EQ(gpt.first_lba, partition_sector);
	CHECK_EQ(gpt.last_lba, partition_sector + total_sectors - 1u);
	CHECK_EQ(gpt.sector_size, 512u);
	CHECK(strcmp(gpt.name, "modem") == 0);
	CHECK_EQ(gta4l_wifi_gpt_find(&io, "missing", &gpt),
	    GTA4L_WIFI_ABSENT);

	/* GPT header CRC and entries CRC are enforced. */
	test_gpt_sector(scratch, "modem", partition_sector,
	    partition_sector + total_sectors - 1u, 2u, 8u, 128u, 1);
	backing.data = scratch;
	CHECK_EQ(gta4l_wifi_gpt_find(&io, "modem", &gpt),
	    GTA4L_WIFI_FORMAT);
	backing.data = disk;
	disk[1024u] ^= 1u; /* entry array byte */
	CHECK_EQ(gta4l_wifi_gpt_find(&io, "modem", &gpt),
	    GTA4L_WIFI_FORMAT);
	disk[1024u] ^= 1u;

	/* FAT16 boot sector and table. */
	put16(part + 11, 512u);
	part[13] = 1u;
	put16(part + 14, 1u);
	part[16] = 2u;
	put16(part + 17, 16u);
	put16(part + 19, (uint16_t)total_sectors);
	part[21] = 0xf8u;
	put16(part + 22, 20u);
	put16(part + 510, 0xaa55u);
	put16(fat + 2u * 2u, 0xffffu); /* cluster 2: root subdir */
	put16(fat + 3u * 2u, 0xffffu); /* cluster 3: readme */
	put16(fat + 4u * 2u, 5u);      /* cluster 4 -> 5 */
	put16(fat + 5u * 2u, 0xffffu);
	put16(fat + 6u * 2u, 0xffffu);
	for (i = 7u; i <= 15u; i++) {
		put16(fat + i * 2u, 0xffffu);
	}
	test_fat_dirent(root + 0, "IMAGE      ", 0x10u, 2u, 0u);
	test_fat_dirent(root + 32, "README  TXT", 0x20u, 3u, 5u);
	memcpy(part + (data_start + 1u) * 512u, "hello", 5u);
	/* Cluster 2 holds the image directory. */
	test_fat_dirent(part + data_start * 512u, "MODEM   MDT",
	    0x20u, 4u, sizeof(content));
	test_fat_dirent(part + data_start * 512u + 32u, "MODEM   B00",
	    0x20u, 6u, sizeof(small));
	test_fat_dirent(part + data_start * 512u + 64u, "MODEM_PR   ",
	    0x10u, 7u, 0u);
	test_fat_dirent(part + data_start * 512u + 96u, "EMPTY   TXT",
	    0x20u, 0u, 0u);
	/* Deep mcfg-style directory chain: 10 components, 74 characters. */
	test_fat_dirent(part + (data_start + 5u) * 512u, "MCFG       ",
	    0x10u, 8u, 0u);
	test_fat_dirent(part + (data_start + 6u) * 512u, "CONFIGS    ",
	    0x10u, 9u, 0u);
	test_fat_dirent(part + (data_start + 7u) * 512u, "MCFG_SW    ",
	    0x10u, 10u, 0u);
	test_fat_dirent(part + (data_start + 8u) * 512u, "GENERIC    ",
	    0x10u, 11u, 0u);
	test_fat_dirent(part + (data_start + 9u) * 512u, "KOREA      ",
	    0x10u, 12u, 0u);
	test_fat_dirent(part + (data_start + 10u) * 512u, "LGU        ",
	    0x10u, 13u, 0u);
	test_fat_dirent(part + (data_start + 11u) * 512u, "COMMERCI   ",
	    0x10u, 14u, 0u);
	test_fat_dirent(part + (data_start + 12u) * 512u, "MCFG_SW MBN",
	    0x20u, 15u, sizeof(deep));
	memcpy(part + (data_start + 13u) * 512u, deep, sizeof(deep));
	for (i = 0u; i < sizeof(content); i++) {
		content[i] = (uint8_t)(i * 37u + 11u);
	}
	for (i = 0u; i < sizeof(small); i++) {
		small[i] = (uint8_t)(0xa0u + i);
	}
	memcpy(part + 44u * 512u, content, 512u);
	memcpy(part + 45u * 512u, content + 512u, sizeof(content) - 512u);
	memcpy(part + 46u * 512u, small, sizeof(small));
	CHECK_EQ(gta4l_wifi_fat_mount(&io, partition_sector * 512u,
	    total_sectors * 512u, &fs), GTA4L_WIFI_OK);
	CHECK_EQ(fs.fat32, 0u);
	CHECK_EQ(fs.cluster_bytes, 512u);
	CHECK_EQ(fs.data_start_sector, data_start);
	CHECK_EQ(gta4l_wifi_fat_find(&fs, "image/modem.mdt", &file),
	    GTA4L_WIFI_OK);
	CHECK_EQ(file.first_cluster, 4u);
	CHECK_EQ(file.bytes, sizeof(content));
	CHECK_EQ(gta4l_wifi_fat_find(&fs, "IMAGE/MODEM.B00", &file),
	    GTA4L_WIFI_OK);
	CHECK_EQ(file.first_cluster, 6u);
	CHECK_EQ(gta4l_wifi_fat_find(&fs, "readme.txt", &file),
	    GTA4L_WIFI_OK);
	CHECK_EQ(file.bytes, 5u);
	CHECK_EQ(gta4l_wifi_fat_find(&fs, "image/nope", &file),
	    GTA4L_WIFI_ABSENT);
	CHECK_EQ(gta4l_wifi_fat_find(&fs, "missing/modem.mdt", &file),
	    GTA4L_WIFI_ABSENT);
	CHECK_EQ(gta4l_wifi_fat_find(&fs, "readme.txt/x", &file),
	    GTA4L_WIFI_ABSENT);
	CHECK_EQ(gta4l_wifi_fat_find(&fs,
	    "image/modem_pr/mcfg/configs/mcfg_sw/generic/korea/lgu/"
	    "commerci/mcfg_sw.mbn", &file), GTA4L_WIFI_OK);
	CHECK_EQ(file.first_cluster, 15u);
	CHECK_EQ(file.bytes, sizeof(deep));
	memset(&pin, 0, sizeof(pin));
	pin.name = "mcfg_sw.mbn";
	pin.bytes = sizeof(deep);
	gta4l_wifi_sha256(deep, sizeof(deep), pin.sha256);
	memset(deep_output, 0xcc, sizeof(deep_output));
	CHECK_EQ(gta4l_wifi_fat_read_pinned(&fs,
	    "image/modem_pr/mcfg/configs/mcfg_sw/generic/korea/lgu/"
	    "commerci/mcfg_sw.mbn", deep_output, sizeof(deep_output),
	    &pin, &out_bytes), GTA4L_WIFI_OK);
	CHECK_EQ(out_bytes, sizeof(deep));
	CHECK_BYTES(deep_output, deep, sizeof(deep));
	memset(&pin, 0, sizeof(pin));
	pin.name = "empty.txt";
	pin.bytes = 0u;
	gta4l_wifi_sha256(deep, 0u, pin.sha256);
	CHECK_EQ(gta4l_wifi_fat_read_pinned(&fs, "image/empty.txt",
	    NULL, 0u, &pin, &out_bytes), GTA4L_WIFI_OK);
	CHECK_EQ(out_bytes, 0u);

	memset(&pin, 0, sizeof(pin));
	pin.name = "modem.mdt";
	pin.bytes = sizeof(content);
	gta4l_wifi_sha256(content, sizeof(content), pin.sha256);
	memset(output, 0xcc, sizeof(output));
	CHECK_EQ(gta4l_wifi_fat_read_pinned(&fs, "image/modem.mdt",
	    output, sizeof(output), &pin, &out_bytes), GTA4L_WIFI_OK);
	CHECK_EQ(out_bytes, sizeof(content));
	CHECK_BYTES(output, content, sizeof(content));
	CHECK_EQ(gta4l_wifi_fat_read_pinned(&fs, "image/modem.mdt",
	    output, sizeof(output) - 1u, &pin, &out_bytes),
	    GTA4L_WIFI_BOUNDS);
	pin.sha256[0] ^= 1u;
	memset(output, 0xcc, sizeof(output));
	CHECK_EQ(gta4l_wifi_fat_read_pinned(&fs, "image/modem.mdt",
	    output, sizeof(output), &pin, &out_bytes),
	    GTA4L_WIFI_MISMATCH);
	for (i = 0u; i < sizeof(output); i++) {
		CHECK_EQ(output[i], 0u);
	}
	pin.sha256[0] ^= 1u;
	pin.bytes = sizeof(content) - 1u;
	CHECK_EQ(gta4l_wifi_fat_read_pinned(&fs, "image/modem.mdt",
	    output, sizeof(output), &pin, &out_bytes),
	    GTA4L_WIFI_MISMATCH);
	/* A broken signature is rejected. */
	part[510] = 0u;
	CHECK_EQ(gta4l_wifi_fat_mount(&io, partition_sector * 512u,
	    total_sectors * 512u, &fs), GTA4L_WIFI_FORMAT);
	/* IO errors propagate. */
	part[510] = 0x55u;
	backing.fail = 1;
	CHECK_EQ(gta4l_wifi_gpt_find(&io, "modem", &gpt), GTA4L_WIFI_IO);
	free(scratch);
	free(disk);
}

static void
test_fat32(void)
{
	const uint32_t partition_sector = 16u;
	const uint32_t total_sectors = 66555u;
	const uint32_t data_start = 1025u;
	const uint32_t disk_bytes = (partition_sector + total_sectors) * 512u;
	uint8_t *disk = calloc(1u, disk_bytes);
	uint8_t *part = disk + partition_sector * 512u;
	uint8_t *fat = part + 512u;
	uint8_t *root = part + data_start * 512u;
	uint8_t content[9] = { 1, 2, 3, 4, 5, 6, 7, 8, 9 };
	uint8_t output[9];
	uint8_t digest[32];
	struct test_block_disk backing;
	struct gta4l_wifi_block_io io;
	struct gta4l_wifi_fat_fs fs;
	struct gta4l_wifi_fat_file file;
	struct gta4l_wifi_firmware_pin pin;
	uint32_t out_bytes = 0u;

	CHECK(disk != NULL);
	put16(part + 11, 512u);
	part[13] = 1u;
	put16(part + 14, 1u);
	part[16] = 2u;
	put16(part + 17, 0u);
	put32(part + 32, total_sectors);
	part[36] = 0u;
	put32(part + 36, 512u);
	put32(part + 44, 2u);
	put16(part + 510, 0xaa55u);
	put32(fat + 0, 0x0ffffff8u);
	put32(fat + 4, 0x0fffffffu);
	put32(fat + 8u, 0x0fffffffu);
	put32(fat + 12u, 0x0fffffffu);
	test_fat_dirent(root, "MODEM   MDT", 0x20u, 3u, sizeof(content));
	memcpy(root + 512u, content, sizeof(content));
	backing.data = disk;
	backing.bytes = disk_bytes;
	backing.fail = 0;
	io.context = &backing;
	io.bytes = disk_bytes;
	io.read = test_disk_read;
	CHECK_EQ(gta4l_wifi_fat_mount(&io, partition_sector * 512u,
	    total_sectors * 512u, &fs), GTA4L_WIFI_OK);
	CHECK_EQ(fs.fat32, 1u);
	CHECK_EQ(fs.root_cluster, 2u);
	CHECK_EQ(gta4l_wifi_fat_find(&fs, "modem.mdt", &file),
	    GTA4L_WIFI_OK);
	CHECK_EQ(file.first_cluster, 3u);
	CHECK_EQ(file.bytes, sizeof(content));
	memset(&pin, 0, sizeof(pin));
	pin.name = "modem.mdt";
	pin.bytes = sizeof(content);
	gta4l_wifi_sha256(content, sizeof(content), digest);
	memcpy(pin.sha256, digest, sizeof(digest));
	CHECK_EQ(gta4l_wifi_fat_read_pinned(&fs, "modem.mdt", output,
	    sizeof(output), &pin, &out_bytes), GTA4L_WIFI_OK);
	CHECK_BYTES(output, content, sizeof(content));
	free(disk);
}

static void
test_mdt(void)
{
	uint8_t image[276];
	const uint32_t phoff = 52u;
	const uint32_t phnum = 5u;
	const uint32_t ehdr = phoff + phnum * 32u;
	const uint32_t hash_size = 64u;
	struct gta4l_wifi_mdt_image parsed;
	uint64_t offset = 0u;

	memset(image, 0, sizeof(image));
	image[0] = 0x7fu;
	image[1] = 'E';
	image[2] = 'L';
	image[3] = 'F';
	image[4] = 1u;
	image[5] = 1u;
	put32(image + 28, phoff);
	put16(image + 42, 32u);
	put16(image + 44, (uint16_t)phnum);
	/* phdr 0: PT_NULL, p_filesz = ELF header + phdrs. */
	put32(image + phoff + 0, 0u);
	put32(image + phoff + 16, ehdr);
	/* phdr 1: hash segment, type bits = 0x02000000. */
	put32(image + phoff + 32 + 0, 0u);
	put32(image + phoff + 32 + 16, hash_size);
	put32(image + phoff + 32 + 24, 0x02200000u);
	/* phdr 2: loadable relocatable segment at 0x4ab00000. */
	put32(image + phoff + 64 + 0, 1u);
	put32(image + phoff + 64 + 12, 0x4ab00000u);
	put32(image + phoff + 64 + 16, 16u);
	put32(image + phoff + 64 + 20, 0x1200u);
	put32(image + phoff + 64 + 24, 0x08000004u);
	/* phdr 3: zero-filesz BSS segment. */
	put32(image + phoff + 96 + 0, 1u);
	put32(image + phoff + 96 + 12, 0x4ab02000u);
	put32(image + phoff + 96 + 16, 0u);
	put32(image + phoff + 96 + 20, 0x1000u);
	put32(image + phoff + 96 + 24, 0x08000006u);
	/* phdr 4: loadable segment at 0x4ab03000. */
	put32(image + phoff + 128 + 0, 1u);
	put32(image + phoff + 128 + 12, 0x4ab03000u);
	put32(image + phoff + 128 + 16, 32u);
	put32(image + phoff + 128 + 20, 32u);
	put32(image + phoff + 128 + 24, 0x08000005u);

	CHECK_EQ(gta4l_wifi_mdt_parse(image, sizeof(image), &parsed),
	    GTA4L_WIFI_OK);
	CHECK_EQ(parsed.segment_count, 3u);
	CHECK_EQ(parsed.phdr_count, 5u);
	CHECK_EQ(parsed.hash_segment, 1u);
	CHECK_EQ(parsed.metadata_bytes, ehdr + hash_size);
	CHECK_EQ(parsed.relocatable, 1u);
	CHECK_EQ(parsed.min_paddr, 0x4ab00000u);
	CHECK_EQ(parsed.max_paddr, 0x4ab04000u);
	CHECK_EQ(parsed.span, 0x4000u);
	CHECK_EQ(parsed.segments[0].index, 2u);
	CHECK_EQ(parsed.segments[1].index, 3u);
	CHECK_EQ(parsed.segments[1].filesz, 0u);
	CHECK_EQ(parsed.segments[2].index, 4u);
	CHECK_EQ(gta4l_wifi_mdt_segment_place(&parsed, 2u, 0x4ab00000ull,
	    0x6900000ull, &offset), GTA4L_WIFI_OK);
	CHECK_EQ(offset, 0u);
	CHECK_EQ(gta4l_wifi_mdt_segment_place(&parsed, 4u, 0x4ab00000ull,
	    0x6900000ull, &offset), GTA4L_WIFI_OK);
	CHECK_EQ(offset, 0x3000u);
	CHECK_EQ(gta4l_wifi_mdt_segment_place(&parsed, 4u, 0x4ab00000ull,
	    0x3000ull, &offset), GTA4L_WIFI_BOUNDS);
	CHECK_EQ(gta4l_wifi_mdt_segment_place(&parsed, 9u, 0x4ab00000ull,
	    0x6900000ull, &offset), GTA4L_WIFI_ABSENT);

	/* Malformed variants. */
	CHECK_EQ(gta4l_wifi_mdt_parse(image, sizeof(image) - 1u, &parsed),
	    GTA4L_WIFI_BOUNDS);
	put32(image + phoff + 0, 1u); /* phdr 0 PT_LOAD is bad */
	CHECK_EQ(gta4l_wifi_mdt_parse(image, sizeof(image), &parsed),
	    GTA4L_WIFI_FORMAT);
	put32(image + phoff + 0, 0u);
	put32(image + phoff + 32 + 24, 0u);    /* remove hash type */
	CHECK_EQ(gta4l_wifi_mdt_parse(image, sizeof(image), &parsed),
	    GTA4L_WIFI_FORMAT);
	put32(image + phoff + 32 + 24, 0x02200000u);
	put32(image + phoff + 128 + 16, 64u);  /* filesz > memsz */
	CHECK_EQ(gta4l_wifi_mdt_parse(image, sizeof(image), &parsed),
	    GTA4L_WIFI_FORMAT);
}

struct test_rpm_mem {
	uint8_t ram[GTA4L_WIFI_RPM_MSG_RAM_SIZE];
	uint32_t kicks;
	uint32_t read_count;
	uint32_t write_count;
};

static uint32_t
test_rpm_read32(void *context, uint32_t offset)
{
	struct test_rpm_mem *mem = context;

	mem->read_count++;
	return get32(mem->ram + offset);
}

static void
test_rpm_write32(void *context, uint32_t offset, uint32_t value)
{
	struct test_rpm_mem *mem = context;

	mem->write_count++;
	put32(mem->ram + offset, value);
}

static void
test_rpm_kick(void *context)
{
	struct test_rpm_mem *mem = context;

	mem->kicks++;
}

static void
test_rpm_fifo_write_bytes(uint8_t *ram, uint32_t entry_offset,
    uint32_t length, uint32_t *head, const uint8_t *data, uint32_t bytes)
{
	uint32_t i;

	for (i = 0u; i < bytes; i++) {
		uint32_t pos = (*head + i) % length;
		uint32_t at = entry_offset + 8u + (pos & ~3u);
		uint32_t word = get32(ram + at);
		uint32_t shift = 8u * (pos & 3u);

		word = (word & ~(0xffu << shift)) |
		    ((uint32_t)data[i] << shift);
		put32(ram + at, word);
	}
	*head = (*head + bytes) % length;
	put32(ram + entry_offset + 4u, *head);
}

struct test_rpm_sink {
	uint8_t packets[4][128];
	uint32_t lengths[4];
	uint32_t count;
};

static void
test_rpm_sink_cb(void *context, const uint8_t *data, size_t length)
{
	struct test_rpm_sink *sink = context;

	if (sink->count < 4u && length <= sizeof(sink->packets[0])) {
		memcpy(sink->packets[sink->count], data, length);
		sink->lengths[sink->count] = (uint32_t)length;
	}
	sink->count++;
}

static void
test_rpm_toc_rx(uint8_t *ram, uint32_t rx_offset, uint32_t rx_length,
    uint32_t *head, uint8_t command, uint16_t param1, uint32_t param2,
    const uint8_t *data, uint32_t data_length)
{
	uint8_t frame[256];
	uint32_t total = (8u + (uint32_t)data_length + 7u) & ~7u;

	memset(frame, 0, sizeof(frame));
	put16(frame + 0, command);
	put16(frame + 2, param1);
	put32(frame + 4, param2);
	if (data_length != 0u) {
		memcpy(frame + 8u, data, data_length);
	}
	test_rpm_fifo_write_bytes(ram, rx_offset, rx_length, head, frame,
	    total);
}

static void
test_rpm_glink(void)
{
	struct test_rpm_mem *mem = calloc(1u, sizeof(*mem));
	struct gta4l_wifi_rpm_io io;
	struct gta4l_wifi_rpm_toc toc;
	struct gta4l_wifi_rpm_glink glink;
	struct gta4l_wifi_rpm_response response;
	struct test_rpm_sink sink;
	uint8_t *toc_raw;
	uint8_t packet[32];
	uint8_t chunk[5] = { 0x20, 0x21, 0x22, 0x23, 0x24 };
	uint8_t chunk2[3] = { 0x25, 0x26, 0x27 };
	uint8_t data_frame[16];
	uint32_t rx_head = 0u;
	uint32_t tx_head;

	CHECK(mem != NULL);
	memset(mem->ram, 0, sizeof(mem->ram));
	toc_raw = mem->ram + GTA4L_WIFI_RPM_MSG_RAM_SIZE -
	    GTA4L_WIFI_RPM_TOC_SIZE;
	put32(toc_raw + 0, GTA4L_WIFI_RPM_TOC_MAGIC);
	put32(toc_raw + 4, 2u);
	put32(toc_raw + 8, GTA4L_WIFI_RPM_TX_FIFO_ID);
	put32(toc_raw + 12, 0x100u);
	put32(toc_raw + 16, 0x200u);
	put32(toc_raw + 20, GTA4L_WIFI_RPM_RX_FIFO_ID);
	put32(toc_raw + 24, 0x400u);
	put32(toc_raw + 28, 0x200u);
	CHECK_EQ(gta4l_wifi_rpm_toc_parse(toc_raw, &toc), GTA4L_WIFI_OK);
	CHECK_EQ(toc.tx_offset, 0x100u);
	CHECK_EQ(toc.tx_length, 0x200u);
	CHECK_EQ(toc.rx_offset, 0x400u);
	CHECK_EQ(toc.rx_length, 0x200u);
	put32(toc_raw + 0, 0xdeadbeefu);
	CHECK_EQ(gta4l_wifi_rpm_toc_parse(toc_raw, &toc),
	    GTA4L_WIFI_UNSUPPORTED);
	put32(toc_raw + 0, GTA4L_WIFI_RPM_TOC_MAGIC);
	put32(toc_raw + 24, 0x6f00u);
	CHECK_EQ(gta4l_wifi_rpm_toc_parse(toc_raw, &toc),
	    GTA4L_WIFI_FORMAT);
	put32(toc_raw + 24, 0x400u);
	put32(toc_raw + 4, 40u);
	CHECK_EQ(gta4l_wifi_rpm_toc_parse(toc_raw, &toc),
	    GTA4L_WIFI_FORMAT);
	put32(toc_raw + 4, 2u);
	CHECK_EQ(gta4l_wifi_rpm_toc_parse(toc_raw, &toc), GTA4L_WIFI_OK);

	io.context = mem;
	io.read32 = test_rpm_read32;
	io.write32 = test_rpm_write32;
	io.kick = test_rpm_kick;
	CHECK_EQ(gta4l_wifi_rpm_glink_init(&glink, &io, &toc),
	    GTA4L_WIFI_OK);
	CHECK_EQ(get32(mem->ram + 0x104u), 0u);
	CHECK_EQ(get32(mem->ram + 0x400u), 0u);
	/* TX buffers start zeroed; place a non-zero sentinel to verify reset. */
	put32(mem->ram + 0x104u, 0u);
	glink.data_cb = test_rpm_sink_cb;
	glink.data_context = &sink;
	memset(&sink, 0, sizeof(sink));
	CHECK_EQ(gta4l_wifi_rpm_glink_send(&glink, packet, 4u),
	    GTA4L_WIFI_FORMAT);
	CHECK_EQ(gta4l_wifi_rpm_glink_start(&glink), GTA4L_WIFI_OK);
	CHECK_EQ(get32(mem->ram + 0x104u), 8u);
	CHECK_EQ(get16(mem->ram + 0x108u), GTA4L_WIFI_GLINK_CMD_VERSION);
	CHECK_EQ(get16(mem->ram + 0x10au), 1u);
	CHECK_EQ(get32(mem->ram + 0x10cu), 0u);
	CHECK_EQ(mem->kicks, 1u);
	CHECK_EQ(gta4l_wifi_rpm_glink_open(&glink, 1u, "rpm_requests"),
	    GTA4L_WIFI_OK);
	CHECK_EQ(get32(mem->ram + 0x104u), 32u);
	CHECK_EQ(get16(mem->ram + 0x110u), GTA4L_WIFI_GLINK_CMD_OPEN);
	CHECK_EQ(get16(mem->ram + 0x112u), 1u);
	CHECK_EQ(get32(mem->ram + 0x114u), 13u);
	CHECK(memcmp(mem->ram + 0x118u, "rpm_requests", 13u) == 0);
	CHECK_EQ(glink.open_sent, 1u);
	CHECK_EQ(glink.channel_up, 0u);

	/* Remote open, open ack and version ack bring the channel up. */
	test_rpm_toc_rx(mem->ram, 0x400u, 0x200u, &rx_head,
	    GTA4L_WIFI_GLINK_CMD_OPEN, 42u, 13u,
	    (const uint8_t *)"rpm_requests", 13u);
	CHECK_EQ(gta4l_wifi_rpm_glink_poll(&glink), GTA4L_WIFI_OK);
	CHECK_EQ(glink.rcid, 42u);
	CHECK_EQ(glink.remote_open_received, 1u);
	CHECK_EQ(glink.channel_up, 0u);
	CHECK_EQ(get32(mem->ram + 0x104u), 40u);
	CHECK_EQ(get16(mem->ram + 0x128u), GTA4L_WIFI_GLINK_CMD_OPEN_ACK);
	CHECK_EQ(get16(mem->ram + 0x12au), 42u);
	CHECK_EQ(get32(mem->ram + 0x400u), 24u);
	{
		uint8_t frame[8];

		put16(frame + 0, GTA4L_WIFI_GLINK_CMD_VERSION);
		put16(frame + 2, 1u);
		put32(frame + 4, 0u);
		test_rpm_fifo_write_bytes(mem->ram, 0x400u, 0x200u,
		    &rx_head, frame, 8u);
	}
	CHECK_EQ(gta4l_wifi_rpm_glink_poll(&glink), GTA4L_WIFI_OK);
	CHECK_EQ(glink.remote_version_seen, 1u);
	CHECK_EQ(get16(mem->ram + 0x130u),
	    GTA4L_WIFI_GLINK_CMD_VERSION_ACK);
	put16(packet, GTA4L_WIFI_GLINK_CMD_VERSION_ACK);
	put16(packet + 2, 1u);
	put32(packet + 4, 0u);
	test_rpm_fifo_write_bytes(mem->ram, 0x400u, 0x200u, &rx_head,
	    packet, 8u);
	put16(packet, GTA4L_WIFI_GLINK_CMD_OPEN_ACK);
	put16(packet + 2, 1u);
	put32(packet + 4, 0u);
	test_rpm_fifo_write_bytes(mem->ram, 0x400u, 0x200u, &rx_head,
	    packet, 8u);
	CHECK_EQ(gta4l_wifi_rpm_glink_poll(&glink), GTA4L_WIFI_OK);
	CHECK_EQ(glink.version_acked, 1u);
	CHECK_EQ(glink.open_ack_received, 1u);
	CHECK_EQ(glink.channel_up, 1u);

	/* Send data: 16-byte intentless TX_DATA header + payload. */
	tx_head = get32(mem->ram + 0x104u);
	memset(packet, 0x5a, 20u);
	CHECK_EQ(gta4l_wifi_rpm_glink_send(&glink, packet, 20u),
	    GTA4L_WIFI_OK);
	CHECK_EQ(get32(mem->ram + 0x104u), (tx_head + 40u) % 0x200u);
	CHECK_EQ(get16(mem->ram + 0x100u + 8u + tx_head),
	    GTA4L_WIFI_GLINK_CMD_TX_DATA);
	CHECK_EQ(get16(mem->ram + 0x100u + 8u + tx_head + 2u), 1u);
	CHECK_EQ(get32(mem->ram + 0x100u + 8u + tx_head + 8u), 20u);
	CHECK_EQ(get32(mem->ram + 0x100u + 8u + tx_head + 12u), 0u);
	CHECK_BYTES(mem->ram + 0x100u + 8u + tx_head + 16u, packet, 20u);
	CHECK_EQ(glink.tx_packets, 1u);
	CHECK_EQ(gta4l_wifi_rpm_glink_send(&glink, packet, 256u + 1u),
	    GTA4L_WIFI_FORMAT);

	/* Fragmented RX TX_DATA + TX_DATA_CONT reassembles one packet. */
	memset(data_frame, 0, sizeof(data_frame));
	put16(data_frame + 0, GTA4L_WIFI_GLINK_CMD_TX_DATA);
	put16(data_frame + 2, 42u);
	put32(data_frame + 4, 0u);
	put32(data_frame + 8, 5u);
	put32(data_frame + 12, 3u);
	{
		uint8_t frame[24];

		memset(frame, 0, sizeof(frame));
		memcpy(frame, data_frame, 16u);
		memcpy(frame + 16u, chunk, 5u);
		test_rpm_fifo_write_bytes(mem->ram, 0x400u, 0x200u,
		    &rx_head, frame, 24u);
	}
	CHECK_EQ(gta4l_wifi_rpm_glink_poll(&glink), GTA4L_WIFI_OK);
	CHECK_EQ(sink.count, 0u);
	CHECK_EQ(glink.rx_active, 1u);
	put16(data_frame + 0, GTA4L_WIFI_GLINK_CMD_TX_DATA_CONT);
	put32(data_frame + 8, 3u);
	put32(data_frame + 12, 0u);
	{
		uint8_t frame[24];

		memset(frame, 0, sizeof(frame));
		memcpy(frame, data_frame, 16u);
		memcpy(frame + 16u, chunk2, 3u);
		test_rpm_fifo_write_bytes(mem->ram, 0x400u, 0x200u,
		    &rx_head, frame, 24u);
	}
	CHECK_EQ(gta4l_wifi_rpm_glink_poll(&glink), GTA4L_WIFI_OK);
	CHECK_EQ(sink.count, 1u);
	CHECK_EQ(sink.lengths[0], 8u);
	CHECK_BYTES(sink.packets[0], chunk, 5u);
	CHECK_BYTES(sink.packets[0] + 5u, chunk2, 3u);
	CHECK_EQ(glink.rx_packets, 1u);
	CHECK_EQ(glink.rx_active, 0u);

	/* READ_NOTIF kicks; unknown command fails closed. */
	{
		uint8_t frame[8];

		memset(frame, 0, sizeof(frame));
		put16(frame, GTA4L_WIFI_GLINK_CMD_READ_NOTIF);
		test_rpm_fifo_write_bytes(mem->ram, 0x400u, 0x200u,
		    &rx_head, frame, 8u);
		CHECK_EQ(gta4l_wifi_rpm_glink_poll(&glink), GTA4L_WIFI_OK);
		CHECK(mem->kicks >= 3u);
		put16(frame, 0x1234u);
		test_rpm_fifo_write_bytes(mem->ram, 0x400u, 0x200u,
		    &rx_head, frame, 8u);
		CHECK_EQ(gta4l_wifi_rpm_glink_poll(&glink),
		    GTA4L_WIFI_UNSUPPORTED);
	}

	/* RPM response parser: success, absent, other error, malformed. */
	{
		uint8_t response_packet[64];

		memset(response_packet, 0, sizeof(response_packet));
		put32(response_packet + 0, GTA4L_WIFI_RPM_SERVICE_REQUEST);
		put32(response_packet + 4, 12u);
		put32(response_packet + 8, GTA4L_WIFI_RPM_MSG_TYPE_MSG_ID);
		put32(response_packet + 12, 4u);
		put32(response_packet + 16, 1u);
		CHECK_EQ(gta4l_wifi_rpm_parse_response(response_packet, 20u,
		    &response), GTA4L_WIFI_OK);
		CHECK_EQ(response.messages, 1u);
		CHECK_EQ(response.success, 1u);
		memset(response_packet, 0, sizeof(response_packet));
		put32(response_packet + 0, GTA4L_WIFI_RPM_SERVICE_REQUEST);
		put32(response_packet + 4, 44u);
		put32(response_packet + 8, GTA4L_WIFI_RPM_MSG_TYPE_ERR);
		put32(response_packet + 12, 24u);
		memcpy(response_packet + 16u,
		    "resource does not exist", 23u);
		put32(response_packet + 40,
		    GTA4L_WIFI_RPM_MSG_TYPE_MSG_ID);
		put32(response_packet + 44, 4u);
		put32(response_packet + 48, 2u);
		CHECK_EQ(gta4l_wifi_rpm_parse_response(response_packet,
		    52u, &response), GTA4L_WIFI_OK);
		CHECK_EQ(response.messages, 2u);
		CHECK_EQ(response.success, 1u);
		CHECK_EQ(response.absent, 1u);
		put32(response_packet + 4, 16u);
		put32(response_packet + 8, GTA4L_WIFI_RPM_MSG_TYPE_ERR);
		put32(response_packet + 12, 8u);
		memcpy(response_packet + 16u, "bad", 4u);
		CHECK_EQ(gta4l_wifi_rpm_parse_response(response_packet, 24u,
		    &response), GTA4L_WIFI_OK);
		CHECK_EQ(response.remote_errors, 1u);
		CHECK_EQ(gta4l_wifi_rpm_parse_response(response_packet, 12u,
		    &response), GTA4L_WIFI_FORMAT);
	}
	free(mem);
}

static void
test_smem_alloc_smp2p(void)
{
	static uint8_t smem[SMEM_BYTES];
	static uint8_t smem_copy[SMEM_BYTES];
	struct smem_buffer buffer;
	struct gta4l_wifi_smem_reader reader;
	struct gta4l_wifi_smem_write_io writer;
	struct gta4l_wifi_smem_layout layout;
	struct gta4l_wifi_smem_item item;
	struct gta4l_wifi_smem_item existing = { 0u, 0u };
	uint8_t payload[GTA4L_WIFI_SMP2P_ITEM_BYTES];
	uint8_t small_payload[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
	uint32_t i;
	int status;

	build_smem(smem);
	memset(&buffer, 0, sizeof(buffer));
	buffer.data = smem;
	buffer.bytes = SMEM_BYTES;
	reader.context = &buffer;
	reader.bytes = SMEM_BYTES;
	reader.read = smem_read_callback;
	writer.context = &buffer;
	writer.write = smem_write_callback;
	CHECK_EQ(gta4l_wifi_smem_parse_layout(&reader, &layout),
	    GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_smp2p_build_outbound(payload,
	    sizeof(payload), GTA4L_WIFI_SMEM_HOST_APPS,
	    GTA4L_WIFI_SMEM_HOST_MODEM, "master-kernel",
	    GTA4L_WIFI_SMP2P_VERSION,
	    GTA4L_WIFI_SMP2P_FEATURE_SSR_ACK),
	    GTA4L_WIFI_SMP2P_ITEM_BYTES);
	CHECK_EQ(get32(payload + 0), 0x504d5324u);
	CHECK_EQ(get32(payload + 4), 0x101u);
	CHECK_EQ(get32(payload + 8), 0x00010000u);
	CHECK_EQ(get32(payload + 12), 0x00010010u);
	CHECK_EQ(get32(payload + 16), 0u);
	CHECK(memcmp(payload + 20u, "master-kernel", 14u) == 0);
	CHECK_EQ(get32(payload + 36u), 0u);
	CHECK_EQ(gta4l_wifi_smp2p_build_outbound(payload, 10u, 0u, 1u,
	    "master-kernel", 1u, 1u), 0u);
	CHECK_EQ(gta4l_wifi_smp2p_build_outbound(payload,
	    sizeof(payload), 0u, 1u, "0123456789abcdef", 1u, 1u), 0u);
	CHECK_EQ(gta4l_wifi_smp2p_build_outbound(payload,
	    sizeof(payload), 0u, 1u, "", 1u, 1u), 0u);
	CHECK_EQ(gta4l_wifi_smp2p_build_outbound(payload,
	    sizeof(payload), 0u, 1u, "master-kernel", 3u, 1u), 0u);

	/* Protected host pair is rejected before any write. */
	i = buffer.writes;
	CHECK_EQ(gta4l_wifi_smem_alloc_uncached(&reader, &writer, &layout,
	    3u, 4u, 428u, small_payload, sizeof(small_payload), &item),
	    GTA4L_WIFI_UNSUPPORTED);
	CHECK_EQ(buffer.writes, i);
	CHECK_EQ(gta4l_wifi_smem_alloc_uncached(&reader, &writer, &layout,
	    GTA4L_WIFI_SMEM_HOST_APPS, GTA4L_WIFI_SMEM_HOST_MODEM,
	    GTA4L_WIFI_SMP2P_ITEM_OUT, payload, sizeof(payload), &item),
	    GTA4L_WIFI_OK);
	CHECK_EQ(item.offset, SMEM_MODEM_OFF + 32u + 16u + 256u + 16u);
	CHECK_EQ(item.bytes, sizeof(payload));
	CHECK_EQ(get32(smem + SMEM_MODEM_OFF + 12u),
	    32u + 16u + 256u + 16u + 344u);
	CHECK(memcmp(smem + item.offset, payload, sizeof(payload)) == 0);
	CHECK_EQ(gta4l_wifi_smem_parse_layout(&reader, &layout),
	    GTA4L_WIFI_OK);
	CHECK_EQ(layout.modem.uncached, 664u);
	CHECK_EQ(gta4l_wifi_smem_find_item(&reader, &layout,
	    GTA4L_WIFI_SMEM_HOST_APPS, GTA4L_WIFI_SMEM_HOST_MODEM,
	    GTA4L_WIFI_SMP2P_ITEM_OUT, &existing), GTA4L_WIFI_OK);
	CHECK_EQ(existing.offset, item.offset);
	CHECK_EQ(existing.bytes, sizeof(payload));
	/* Existing item is overwritten in place, not appended. */
	memset(small_payload, 0x77, sizeof(small_payload));
	CHECK_EQ(gta4l_wifi_smem_alloc_uncached(&reader, &writer, &layout,
	    GTA4L_WIFI_SMEM_HOST_APPS, GTA4L_WIFI_SMEM_HOST_MODEM,
	    GTA4L_WIFI_SMP2P_ITEM_OUT, small_payload, sizeof(small_payload),
	    &item), GTA4L_WIFI_OK);
	CHECK_EQ(smem[item.offset], 0x77u);
	CHECK_EQ(get32(smem + SMEM_MODEM_OFF + 12u), 664u);
	/* A too-large existing item size fails closed. */
	{
		uint8_t too_big[GTA4L_WIFI_SMP2P_ITEM_BYTES + 1u];

		memset(too_big, 0, sizeof(too_big));
		CHECK_EQ(gta4l_wifi_smem_alloc_uncached(&reader, &writer,
		    &layout, GTA4L_WIFI_SMEM_HOST_APPS,
		    GTA4L_WIFI_SMEM_HOST_MODEM,
		    GTA4L_WIFI_SMP2P_ITEM_OUT, too_big, sizeof(too_big),
		    &item), GTA4L_WIFI_MISMATCH);
	}
	/* New item that cannot fit returns bounds without moving free offset. */
	{
		uint8_t huge[SMEM_MODEM_BYTES];

		memset(huge, 0, sizeof(huge));
		CHECK_EQ(gta4l_wifi_smem_alloc_uncached(&reader, &writer,
		    &layout, GTA4L_WIFI_SMEM_HOST_APPS,
		    GTA4L_WIFI_SMEM_HOST_MODEM, 429u, huge,
		    sizeof(huge), &item), GTA4L_WIFI_BOUNDS);
		CHECK_EQ(get32(smem + SMEM_MODEM_OFF + 12u), 664u);
	}
	/* Writer error propagates. */
	memcpy(smem_copy, smem, SMEM_BYTES);
	buffer.data = smem_copy;
	buffer.fail_all = 1;
	CHECK_EQ(gta4l_wifi_smem_alloc_uncached(&reader, &writer, &layout,
	    GTA4L_WIFI_SMEM_HOST_APPS, GTA4L_WIFI_SMEM_HOST_MODEM,
	    430u, small_payload, sizeof(small_payload), &item),
	    GTA4L_WIFI_IO);
	buffer.fail_all = 0;
	buffer.data = smem;
	(void)status;
}

static void
test_pas_and_modem_pins(void)
{
	struct gta4l_wifi_scm_call call;
	const struct gta4l_wifi_firmware_pin *pin;

	gta4l_wifi_scm_pas_init_image(4u, 0x12345000ull, &call);
	CHECK_EQ(call.function,
	    gta4l_wifi_scm_function(2u, 2u, 0x01u, 0));
	CHECK_EQ(call.arginfo, 0x82u);
	CHECK_EQ(call.args[0], 4u);
	CHECK_EQ(call.args[1], 0x12345000ull);
	gta4l_wifi_scm_pas_mem_setup(4u, 0x4ab00000ull, 0x6900000ull,
	    &call);
	CHECK_EQ(call.function,
	    gta4l_wifi_scm_function(2u, 2u, 0x02u, 0));
	CHECK_EQ(call.arginfo, 3u);
	CHECK_EQ(call.args[0], 4u);
	CHECK_EQ(call.args[1], 0x4ab00000ull);
	CHECK_EQ(call.args[2], 0x6900000ull);
	gta4l_wifi_scm_pas_auth_and_reset(4u, &call);
	CHECK_EQ(call.function,
	    gta4l_wifi_scm_function(2u, 2u, 0x05u, 0));
	CHECK_EQ(call.arginfo, 1u);
	CHECK_EQ(call.args[0], 4u);
	CHECK_EQ(gta4l_wifi_scm_call_ok(0, 0), 1);
	CHECK_EQ(gta4l_wifi_scm_call_ok(1, 0), 0);
	CHECK_EQ(gta4l_wifi_scm_call_ok(0, 1), 0);

	CHECK_EQ(gta4l_wifi_modem_pin_count, 28u);
	pin = gta4l_wifi_modem_pin_find("modem.mdt");
	CHECK(pin != NULL && pin->bytes == 9100u);
	pin = gta4l_wifi_modem_pin_find("MODEM.B22");
	CHECK(pin != NULL && pin->bytes == 28991552u);
	CHECK_EQ(gta4l_wifi_modem_pin_find("modem.b13"), NULL);
	CHECK_EQ(gta4l_wifi_modem_pin_find("wlanmdsp.mbn"), NULL);
}


/* ---- W3 GLINK native, rmtfs, SCM assign and WLFW additions ------------ */
struct test_glink_mem {
	uint8_t *mem;
	uint32_t bytes;
	uint32_t kicks;
};

static uint32_t
test_glink_read32(void *context, uint32_t offset)
{
	struct test_glink_mem *memory = context;

	if (offset > memory->bytes - 4u) {
		return 0u;
	}
	return get32(memory->mem + offset);
}

static void
test_glink_write32(void *context, uint32_t offset, uint32_t value)
{
	struct test_glink_mem *memory = context;

	if (offset <= memory->bytes - 4u) {
		put32(memory->mem + offset, value);
	}
}

static void
test_glink_barrier(void *context)
{
	(void)context;
}

static void
test_glink_kick(void *context)
{
	struct test_glink_mem *memory = context;

	memory->kicks++;
}

static void
test_glink_push_rx(struct test_glink_mem *memory,
    struct gta4l_wifi_glink *glink, const uint8_t *message,
    uint32_t length)
{
	uint32_t head = get32(memory->mem + glink->desc_offset + 12u);
	uint32_t padded = (length + 7u) & ~7u;
	uint32_t i;

	if (head + padded > glink->rx_bytes) {
		/* Test messages fit before wrap; only one wrap test needs it. */
		uint32_t first = glink->rx_bytes - head;

		memcpy(memory->mem + glink->rx_offset + head, message,
		    first < length ? first : length);
		if (length > first) {
			memcpy(memory->mem + glink->rx_offset, message + first,
			    length - first);
		}
	} else {
		memcpy(memory->mem + glink->rx_offset + head, message, length);
	}
	for (i = length; i < padded; i++) {
		uint32_t at = (head + i) % glink->rx_bytes;

		memory->mem[glink->rx_offset + at] = 0u;
	}
	head = (head + padded) % glink->rx_bytes;
	put32(memory->mem + glink->desc_offset + 12u, head);
}

struct test_glink_sink {
	uint32_t calls;
	uint32_t length;
	uint8_t data[256];
};

static void
test_glink_data_cb(void *context, const uint8_t *data, size_t length)
{
	struct test_glink_sink *sink = context;

	sink->calls++;
	sink->length = (uint32_t)length;
	if (length <= sizeof(sink->data)) {
		memcpy(sink->data, data, length);
	}
}

static void
test_glink_native(void)
{
	static uint8_t memory_bytes[0x10000];
	static uint8_t intent_a[1024];
	static uint8_t intent_b[1024];
	uint8_t *intent_buffers[2];
	uint32_t intent_sizes[2];
	struct test_glink_mem memory;
	struct gta4l_wifi_glink_io io;
	struct gta4l_wifi_glink glink;
	struct test_glink_sink sink;
	uint8_t message[64];
	uint32_t tx_position = 0u;
	uint32_t length = 0u;
	const uint8_t *sent;

	memset(memory_bytes, 0, sizeof(memory_bytes));
	memset(&memory, 0, sizeof(memory));
	memory.mem = memory_bytes;
	memory.bytes = sizeof(memory_bytes);
	memset(&io, 0, sizeof(io));
	io.context = &memory;
	io.read32 = test_glink_read32;
	io.write32 = test_glink_write32;
	io.barrier = test_glink_barrier;
	io.kick = test_glink_kick;
	memset(&glink, 0, sizeof(glink));
	CHECK_EQ(gta4l_wifi_glink_init(&glink, &io, 0x1000u, 0x2000u,
	    0x4000u, 0x6000u, 0x4000u), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_glink_init(&glink, &io, 0x1001u, 0x2000u,
	    0x4000u, 0x6000u, 0x4000u), GTA4L_WIFI_FORMAT);
	intent_buffers[0] = intent_a;
	intent_buffers[1] = intent_b;
	intent_sizes[0] = sizeof(intent_a);
	intent_sizes[1] = sizeof(intent_b);
	CHECK_EQ(gta4l_wifi_glink_config_intents(&glink, intent_buffers,
	    intent_sizes, 2u), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_glink_config_intents(&glink, intent_buffers,
	    intent_sizes, 0u), GTA4L_WIFI_FORMAT);
	CHECK_EQ(gta4l_wifi_glink_start(&glink), GTA4L_WIFI_OK);
	CHECK_EQ(glink.version_sent, 1u);
	CHECK_EQ(memory.kicks, 1u);
	CHECK_EQ(get32(memory_bytes + 0x1000u + 4u), 8u);
	CHECK_EQ(get32(memory_bytes + 0x1000u + 8u), 0u);
	sent = memory_bytes + 0x2000u;
	CHECK_EQ(get16(sent + 0u), GTA4L_WIFI_GLINK_CMD_VERSION);
	CHECK_EQ(get16(sent + 2u), 1u);
	CHECK_EQ(get32(sent + 4u), GTA4L_WIFI_GLINK_FEATURE_REUSE);
	tx_position = 8u;

	/* Remote VERSION with unsupported extra features: negotiate to bit 0. */
	memset(message, 0, sizeof(message));
	put16(message + 0u, GTA4L_WIFI_GLINK_CMD_VERSION);
	put16(message + 2u, 1u);
	put32(message + 4u, 7u);
	test_glink_push_rx(&memory, &glink, message, 8u);
	CHECK_EQ(gta4l_wifi_glink_poll(&glink), GTA4L_WIFI_OK);
	CHECK_EQ(glink.remote_version_seen, 1u);
	CHECK_EQ(glink.features, 1u);
	sent = memory_bytes + 0x2000u + tx_position;
	CHECK_EQ(get16(sent + 0u), GTA4L_WIFI_GLINK_CMD_VERSION_ACK);
	CHECK_EQ(get16(sent + 2u), 1u);
	CHECK_EQ(get32(sent + 4u), 1u);
	tx_position += 8u;

	/* Remote opens IPCRTR; we ack and open our side with the same name. */
	memset(message, 0, sizeof(message));
	put16(message + 0u, GTA4L_WIFI_GLINK_CMD_OPEN);
	put16(message + 2u, 5u);
	put32(message + 4u, 7u);
	memcpy(message + 8u, "IPCRTR\0", 7u);
	test_glink_push_rx(&memory, &glink, message, 16u);
	CHECK_EQ(gta4l_wifi_glink_poll(&glink), GTA4L_WIFI_OK);
	CHECK_EQ(glink.remote_open_seen, 1u);
	CHECK_EQ(glink.rcid, 5u);
	CHECK_EQ(glink.local_open_sent, 1u);
	sent = memory_bytes + 0x2000u + tx_position;
	CHECK_EQ(get16(sent + 0u), GTA4L_WIFI_GLINK_CMD_OPEN_ACK);
	CHECK_EQ(get16(sent + 2u), 5u);
	CHECK_EQ(get32(sent + 4u), 0u);
	tx_position += 8u;
	sent = memory_bytes + 0x2000u + tx_position;
	CHECK_EQ(get16(sent + 0u), GTA4L_WIFI_GLINK_CMD_OPEN);
	CHECK_EQ(get16(sent + 2u), 1u);
	CHECK_EQ(get32(sent + 4u), 7u);
	CHECK(memcmp(sent + 8u, "IPCRTR\0", 7u) == 0);
	tx_position += 16u;

	/* OPEN_ACK makes the channel up and advertises both local intents. */
	memset(message, 0, sizeof(message));
	put16(message + 0u, GTA4L_WIFI_GLINK_CMD_OPEN_ACK);
	put16(message + 2u, 1u);
	test_glink_push_rx(&memory, &glink, message, 8u);
	CHECK_EQ(gta4l_wifi_glink_poll(&glink), GTA4L_WIFI_OK);
	CHECK_EQ(glink.open_ack_received, 1u);
	CHECK_EQ(glink.channel_up, 1u);
	sent = memory_bytes + 0x2000u + tx_position;
	CHECK_EQ(get16(sent + 0u), GTA4L_WIFI_GLINK_CMD_INTENT);
	CHECK_EQ(get16(sent + 2u), 1u);
	CHECK_EQ(get32(sent + 4u), 1u);
	CHECK_EQ(get32(sent + 8u), 1024u);
	CHECK_EQ(get32(sent + 12u), 1u);
	tx_position += 16u;
	sent = memory_bytes + 0x2000u + tx_position;
	CHECK_EQ(get16(sent + 0u), GTA4L_WIFI_GLINK_CMD_INTENT);
	CHECK_EQ(get32(sent + 8u), 1024u);
	CHECK_EQ(get32(sent + 12u), 2u);
	tx_position += 16u;
	CHECK_EQ(glink.local[0].id, 1u);
	CHECK_EQ(glink.local[1].id, 2u);

	CHECK_EQ(gta4l_wifi_glink_send(&glink,
	    (const uint8_t *)"hello", 5u), GTA4L_WIFI_AGAIN);
	CHECK_EQ(gta4l_wifi_glink_request_intent(&glink, 120u),
	    GTA4L_WIFI_OK);
	sent = memory_bytes + 0x2000u + tx_position;
	CHECK_EQ(get16(sent + 0u), GTA4L_WIFI_GLINK_CMD_RX_INTENT_REQ);
	CHECK_EQ(get16(sent + 2u), 1u);
	CHECK_EQ(get32(sent + 4u), 120u);
	tx_position += 8u;

	/* Remote advertises two usable intents. */
	memset(message, 0, sizeof(message));
	put16(message + 0u, GTA4L_WIFI_GLINK_CMD_INTENT);
	put16(message + 2u, 5u);
	put32(message + 4u, 2u);
	put32(message + 8u, 64u);
	put32(message + 12u, 10u);
	put32(message + 16u, 2048u);
	put32(message + 20u, 11u);
	test_glink_push_rx(&memory, &glink, message, 24u);
	CHECK_EQ(gta4l_wifi_glink_poll(&glink), GTA4L_WIFI_OK);
	CHECK_EQ(glink.remote[0].valid, 1u);
	CHECK_EQ(glink.remote[0].size, 64u);
	CHECK_EQ(glink.remote[0].id, 10u);
	CHECK_EQ(glink.remote[1].size, 2048u);
	CHECK_EQ(gta4l_wifi_glink_send(&glink,
	    (const uint8_t *)"hello", 5u), GTA4L_WIFI_OK);
	sent = memory_bytes + 0x2000u + tx_position;
	CHECK_EQ(get16(sent + 0u), GTA4L_WIFI_GLINK_CMD_TX_DATA);
	CHECK_EQ(get16(sent + 2u), 1u);
	CHECK_EQ(get32(sent + 4u), 10u);
	CHECK_EQ(get32(sent + 8u), 5u);
	CHECK_EQ(get32(sent + 12u), 0u);
	CHECK(memcmp(sent + 16u, "hello", 5u) == 0);
	tx_position += 24u;
	CHECK_EQ(glink.remote[0].busy, 1u);

	/* Incoming data uses local intent 1, then is returned with reuse. */
	memset(&sink, 0, sizeof(sink));
	glink.data_cb = test_glink_data_cb;
	glink.data_context = &sink;
	memset(message, 0, sizeof(message));
	put16(message + 0u, GTA4L_WIFI_GLINK_CMD_TX_DATA);
	put16(message + 2u, 5u);
	put32(message + 4u, 1u);
	put32(message + 8u, 10u);
	put32(message + 12u, 0u);
	memcpy(message + 16u, "abcdefghij", 10u);
	test_glink_push_rx(&memory, &glink, message, 26u);
	CHECK_EQ(gta4l_wifi_glink_poll(&glink), GTA4L_WIFI_OK);
	CHECK_EQ(sink.calls, 1u);
	CHECK_EQ(sink.length, 10u);
	CHECK(memcmp(sink.data, "abcdefghij", 10u) == 0);
	CHECK_EQ(glink.local[0].fill, 0u);
	CHECK_EQ(glink.local[0].id, 1u);
	sent = memory_bytes + 0x2000u + tx_position;
	CHECK_EQ(get16(sent + 0u),
	    GTA4L_WIFI_GLINK_CMD_RX_DONE_W_REUSE);
	CHECK_EQ(get16(sent + 2u), 1u);
	CHECK_EQ(get32(sent + 4u), 1u);
	tx_position += 8u;

	/* Continuation chunk reassembles on local intent 2. */
	memset(&sink, 0, sizeof(sink));
	memset(message, 0, sizeof(message));
	put16(message + 0u, GTA4L_WIFI_GLINK_CMD_TX_DATA);
	put16(message + 2u, 5u);
	put32(message + 4u, 2u);
	put32(message + 8u, 5u);
	put32(message + 12u, 5u);
	memcpy(message + 16u, "12345", 5u);
	test_glink_push_rx(&memory, &glink, message, 21u);
	CHECK_EQ(gta4l_wifi_glink_poll(&glink), GTA4L_WIFI_OK);
	CHECK_EQ(sink.calls, 0u);
	memset(message, 0, sizeof(message));
	put16(message + 0u, GTA4L_WIFI_GLINK_CMD_TX_DATA_CONT);
	put16(message + 2u, 5u);
	put32(message + 4u, 2u);
	put32(message + 8u, 5u);
	put32(message + 12u, 0u);
	memcpy(message + 16u, "67890", 5u);
	test_glink_push_rx(&memory, &glink, message, 21u);
	CHECK_EQ(gta4l_wifi_glink_poll(&glink), GTA4L_WIFI_OK);
	CHECK_EQ(sink.calls, 1u);
	CHECK_EQ(sink.length, 10u);
	CHECK(memcmp(sink.data, "1234567890", 10u) == 0);
	sent = memory_bytes + 0x2000u + tx_position;
	CHECK_EQ(get16(sent + 0u),
	    GTA4L_WIFI_GLINK_CMD_RX_DONE_W_REUSE);
	CHECK_EQ(get32(sent + 4u), 2u);
	tx_position += 8u;

	/* Remote RX_DONE_W_REUSE frees its intent for another send. */
	memset(message, 0, sizeof(message));
	put16(message + 0u, GTA4L_WIFI_GLINK_CMD_RX_DONE_W_REUSE);
	put16(message + 2u, 5u);
	put32(message + 4u, 10u);
	test_glink_push_rx(&memory, &glink, message, 8u);
	CHECK_EQ(gta4l_wifi_glink_poll(&glink), GTA4L_WIFI_OK);
	CHECK_EQ(glink.remote[0].busy, 0u);
	CHECK_EQ(glink.remote[0].valid, 1u);
	CHECK_EQ(gta4l_wifi_glink_send(&glink,
	    (const uint8_t *)"again", 5u), GTA4L_WIFI_OK);
	tx_position += 24u;
	/* Only a 2048-byte intent is left; 4096 bytes cannot fit. */
	{
		static uint8_t large[4096];

		memset(large, 0x55, sizeof(large));
		CHECK_EQ(gta4l_wifi_glink_send(&glink, large,
		    sizeof(large)), GTA4L_WIFI_AGAIN);
	}

	/* Unknown command stops the link closed. */
	memset(message, 0, sizeof(message));
	put16(message + 0u, 0x99u);
	put32(message + 4u, 0u);
	test_glink_push_rx(&memory, &glink, message, 8u);
	CHECK_EQ(gta4l_wifi_glink_poll(&glink),
	    GTA4L_WIFI_UNSUPPORTED);
	CHECK_EQ(glink.failed, 1u);
	CHECK_EQ(gta4l_wifi_glink_send(&glink,
	    (const uint8_t *)"x", 1u), GTA4L_WIFI_IO);
	(void)length;
}

static size_t
test_rmtfs_request(uint8_t *out, size_t capacity, uint16_t transaction,
    uint16_t message_id)
{
	struct gta4l_wifi_qmi_builder builder;

	gta4l_wifi_qmi_begin(&builder, out, capacity, GTA4L_WIFI_QMI_REQUEST,
	    transaction, message_id);
	return builder.used;
}

static void
test_rmtfs(void)
{
	static uint8_t shared[4u * GTA4L_WIFI_RMTFS_SECTOR_BYTES];
	static uint8_t file_data[4u * GTA4L_WIFI_RMTFS_SECTOR_BYTES];
	struct gta4l_wifi_rmtfs rmtfs;
	struct gta4l_wifi_qmi_builder builder;
	struct gta4l_wifi_qmi_message message;
	uint8_t request[256];
	uint8_t response[128];
	uint8_t value[32];
	const uint8_t *tlv = NULL;
	uint16_t tlv_length = 0;
	size_t request_length;
	size_t response_length = 0;
	size_t i;

	memset(shared, 0, sizeof(shared));
	for (i = 0; i < sizeof(file_data); i++) {
		file_data[i] = (uint8_t)(i * 7u + 3u);
	}
	gta4l_wifi_rmtfs_init(&rmtfs, shared, 0x4a800000ull,
	    sizeof(shared));
	CHECK_EQ(gta4l_wifi_rmtfs_handle(&rmtfs, request, 0u, response,
	    sizeof(response), &response_length), GTA4L_WIFI_FORMAT);
	CHECK_EQ(gta4l_wifi_rmtfs_add_file(&rmtfs, "/boot/modem_fsg",
	    file_data, sizeof(file_data)), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_rmtfs_add_file(&rmtfs, "/boot/modem_fsg",
	    file_data, sizeof(file_data)), GTA4L_WIFI_MISMATCH);
	CHECK_EQ(gta4l_wifi_rmtfs_add_file(&rmtfs, "/boot/modem_fs1",
	    file_data, 512u), GTA4L_WIFI_OK);

	/* OPEN known path */
	gta4l_wifi_qmi_begin(&builder, request, sizeof(request),
	    GTA4L_WIFI_QMI_REQUEST, 7u, GTA4L_WIFI_RMTFS_CMD_OPEN);
	gta4l_wifi_qmi_add_tlv(&builder, 0x01u,
	    (const uint8_t *)"/boot/modem_fsg", 15u);
	request_length = gta4l_wifi_qmi_finish(&builder);
	CHECK_EQ(gta4l_wifi_rmtfs_handle(&rmtfs, request, request_length,
	    response, sizeof(response), &response_length), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_qmi_parse(response, response_length,
	    &message), GTA4L_WIFI_OK);
	CHECK_EQ(message.type, GTA4L_WIFI_QMI_RESPONSE);
	CHECK_EQ(message.transaction, 7u);
	CHECK_EQ(message.message_id, GTA4L_WIFI_RMTFS_CMD_OPEN);
	CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x02u, &tlv, &tlv_length),
	    GTA4L_WIFI_OK);
	CHECK_EQ(tlv_length, 4u);
	CHECK_EQ(get16(tlv + 0u), 0u);
	CHECK_EQ(get16(tlv + 2u), 0u);
	CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x10u, &tlv, &tlv_length),
	    GTA4L_WIFI_OK);
	CHECK_EQ(tlv_length, 4u);
	CHECK_EQ(get32(tlv), 1u);
	CHECK_EQ(rmtfs.opened[0], 1u);
	CHECK_EQ(rmtfs.last_caller, 1u);

	/* OPEN unknown path fails with result 1 error 1 and no caller id. */
	gta4l_wifi_qmi_begin(&builder, request, sizeof(request),
	    GTA4L_WIFI_QMI_REQUEST, 8u, GTA4L_WIFI_RMTFS_CMD_OPEN);
	gta4l_wifi_qmi_add_tlv(&builder, 0x01u,
	    (const uint8_t *)"/boot/unknown", 12u);
	request_length = gta4l_wifi_qmi_finish(&builder);
	CHECK_EQ(gta4l_wifi_rmtfs_handle(&rmtfs, request, request_length,
	    response, sizeof(response), &response_length), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_qmi_parse(response, response_length,
	    &message), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x02u, &tlv, &tlv_length),
	    GTA4L_WIFI_OK);
	CHECK_EQ(get16(tlv + 0u), 1u);
	CHECK_EQ(get16(tlv + 2u), 1u);
	CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x10u, &tlv, &tlv_length),
	    GTA4L_WIFI_ABSENT);

	/* ALLOC_BUFF returns the shared physical address. */
	gta4l_wifi_qmi_begin(&builder, request, sizeof(request),
	    GTA4L_WIFI_QMI_REQUEST, 9u, GTA4L_WIFI_RMTFS_CMD_ALLOC_BUFF);
	gta4l_wifi_qmi_add_u32(&builder, 0x01u, 1u);
	gta4l_wifi_qmi_add_u32(&builder, 0x02u, 1024u);
	request_length = gta4l_wifi_qmi_finish(&builder);
	CHECK_EQ(gta4l_wifi_rmtfs_handle(&rmtfs, request, request_length,
	    response, sizeof(response), &response_length), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_qmi_parse(response, response_length,
	    &message), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x10u, &tlv, &tlv_length),
	    GTA4L_WIFI_OK);
	CHECK_EQ(tlv_length, 8u);
	CHECK_EQ(get32(tlv), 0x4a800000u);
	CHECK_EQ(get32(tlv + 4u), 0u);
	/* Too large a buffer is refused. */
	gta4l_wifi_qmi_begin(&builder, request, sizeof(request),
	    GTA4L_WIFI_QMI_REQUEST, 10u, GTA4L_WIFI_RMTFS_CMD_ALLOC_BUFF);
	gta4l_wifi_qmi_add_u32(&builder, 0x02u, sizeof(shared) + 1u);
	request_length = gta4l_wifi_qmi_finish(&builder);
	CHECK_EQ(gta4l_wifi_rmtfs_handle(&rmtfs, request, request_length,
	    response, sizeof(response), &response_length), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_qmi_parse(response, response_length,
	    &message), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x02u, &tlv, &tlv_length),
	    GTA4L_WIFI_OK);
	CHECK_EQ(get16(tlv + 0u), 1u);

	/* RW_IOVEC read direction copies file -> shared. */
	gta4l_wifi_qmi_begin(&builder, request, sizeof(request),
	    GTA4L_WIFI_QMI_REQUEST, 11u, GTA4L_WIFI_RMTFS_CMD_RW_IOVEC);
	gta4l_wifi_qmi_add_u32(&builder, 0x01u, 1u);
	gta4l_wifi_qmi_add_u8(&builder, 0x02u, 0u);
	value[0] = 1u;
	put32(value + 1u, 1u); /* sector 1 */
	put32(value + 5u, 0x4a800000u + 512u); /* absolute phys */
	put32(value + 9u, 2u);
	gta4l_wifi_qmi_add_tlv(&builder, 0x03u, value, 13u);
	gta4l_wifi_qmi_add_u8(&builder, 0x04u, 1u);
	request_length = gta4l_wifi_qmi_finish(&builder);
	CHECK_EQ(gta4l_wifi_rmtfs_handle(&rmtfs, request, request_length,
	    response, sizeof(response), &response_length), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_qmi_parse(response, response_length,
	    &message), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x02u, &tlv, &tlv_length),
	    GTA4L_WIFI_OK);
	CHECK_EQ(get16(tlv + 0u), 0u);
	CHECK(memcmp(shared + 512u, file_data + 512u, 1024u) == 0);
	CHECK_EQ(rmtfs.sectors_read, 2u);
	CHECK_EQ(rmtfs.last_message_id, GTA4L_WIFI_RMTFS_CMD_RW_IOVEC);

	/* RW_IOVEC write direction updates the RAM shadow only. */
	memcpy(shared + 1536u, "ABCDEFGH", 8u);
	gta4l_wifi_qmi_begin(&builder, request, sizeof(request),
	    GTA4L_WIFI_QMI_REQUEST, 12u, GTA4L_WIFI_RMTFS_CMD_RW_IOVEC);
	gta4l_wifi_qmi_add_u32(&builder, 0x01u, 1u);
	gta4l_wifi_qmi_add_u8(&builder, 0x02u, 1u);
	value[0] = 1u;
	put32(value + 1u, 3u); /* sector 3 */
	put32(value + 5u, 0x4a800000u + 1536u);
	put32(value + 9u, 1u);
	gta4l_wifi_qmi_add_tlv(&builder, 0x03u, value, 13u);
	request_length = gta4l_wifi_qmi_finish(&builder);
	CHECK_EQ(gta4l_wifi_rmtfs_handle(&rmtfs, request, request_length,
	    response, sizeof(response), &response_length), GTA4L_WIFI_OK);
	CHECK(memcmp(file_data + 1536u, "ABCDEFGH", 8u) == 0);
	CHECK_EQ(rmtfs.sectors_written, 1u);

	/* Out-of-range physical address is refused. */
	gta4l_wifi_qmi_begin(&builder, request, sizeof(request),
	    GTA4L_WIFI_QMI_REQUEST, 13u, GTA4L_WIFI_RMTFS_CMD_RW_IOVEC);
	gta4l_wifi_qmi_add_u32(&builder, 0x01u, 1u);
	gta4l_wifi_qmi_add_u8(&builder, 0x02u, 0u);
	value[0] = 1u;
	put32(value + 1u, 0u);
	put32(value + 5u, 0x4a800000u + sizeof(shared));
	put32(value + 9u, 1u);
	gta4l_wifi_qmi_add_tlv(&builder, 0x03u, value, 13u);
	request_length = gta4l_wifi_qmi_finish(&builder);
	CHECK_EQ(gta4l_wifi_rmtfs_handle(&rmtfs, request, request_length,
	    response, sizeof(response), &response_length), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_qmi_parse(response, response_length,
	    &message), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x02u, &tlv, &tlv_length),
	    GTA4L_WIFI_OK);
	CHECK_EQ(get16(tlv + 0u), 1u);
	CHECK_EQ(get16(tlv + 2u), 1u);

	/* Unsupported direction is refused before touching the RAM shadow. */
	memcpy(shared + 512u, "ZZZZZZZZ", 8u);
	gta4l_wifi_qmi_begin(&builder, request, sizeof(request),
	    GTA4L_WIFI_QMI_REQUEST, 17u, GTA4L_WIFI_RMTFS_CMD_RW_IOVEC);
	gta4l_wifi_qmi_add_u32(&builder, 0x01u, 1u);
	gta4l_wifi_qmi_add_u8(&builder, 0x02u, 2u);
	value[0] = 1u;
	put32(value + 1u, 3u);
	put32(value + 5u, 0x4a800000u + 512u);
	put32(value + 9u, 1u);
	gta4l_wifi_qmi_add_tlv(&builder, 0x03u, value, 13u);
	request_length = gta4l_wifi_qmi_finish(&builder);
	CHECK_EQ(gta4l_wifi_rmtfs_handle(&rmtfs, request, request_length,
	    response, sizeof(response), &response_length), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_qmi_parse(response, response_length,
	    &message), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x02u, &tlv, &tlv_length),
	    GTA4L_WIFI_OK);
	CHECK_EQ(get16(tlv + 0u), 1u);
	CHECK_EQ(get16(tlv + 2u), 2u);
	CHECK(memcmp(file_data + 1536u, "ABCDEFGH", 8u) == 0);
	CHECK_EQ(rmtfs.sectors_written, 1u);

	/* GET_DEV_ERROR and CLOSE succeed; unknown id is unsupported. */
	gta4l_wifi_qmi_begin(&builder, request, sizeof(request),
	    GTA4L_WIFI_QMI_REQUEST, 14u,
	    GTA4L_WIFI_RMTFS_CMD_GET_DEV_ERROR);
	gta4l_wifi_qmi_add_u32(&builder, 0x01u, 1u);
	request_length = gta4l_wifi_qmi_finish(&builder);
	CHECK_EQ(gta4l_wifi_rmtfs_handle(&rmtfs, request, request_length,
	    response, sizeof(response), &response_length), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_qmi_parse(response, response_length,
	    &message), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x10u, &tlv, &tlv_length),
	    GTA4L_WIFI_OK);
	CHECK_EQ(tlv_length, 1u);
	CHECK_EQ(tlv[0], 0u);
	request_length = test_rmtfs_request(request, sizeof(request), 15u,
	    GTA4L_WIFI_RMTFS_CMD_CLOSE);
	CHECK_EQ(gta4l_wifi_rmtfs_handle(&rmtfs, request, request_length,
	    response, sizeof(response), &response_length), GTA4L_WIFI_OK);
	request_length = test_rmtfs_request(request, sizeof(request), 16u,
	    0x30u);
	CHECK_EQ(gta4l_wifi_rmtfs_handle(&rmtfs, request, request_length,
	    response, sizeof(response), &response_length),
	    GTA4L_WIFI_UNSUPPORTED);
	CHECK_EQ(rmtfs.errors, 4u);
}

static void
test_scm_assign_and_wlfw_additions(void)
{
	static uint8_t page[4096];
	static uint8_t message_bytes[128];
	struct gta4l_wifi_scm_call call;
	struct gta4l_wifi_scm_vmperm to[4];
	const uint32_t from[1] = { GTA4L_WIFI_VMID_HLOS };
	struct gta4l_wifi_qmi_builder builder;
	struct gta4l_wifi_qmi_message message;
	struct gta4l_wifi_wlfw_msa_region regions[2];
	size_t count = 0u;
	size_t length;
	uint8_t result[4] = { 0, 0, 0, 0 };
	uint8_t region[14];

	memset(page, 0xaa, sizeof(page));
	to[0].vmid = GTA4L_WIFI_VMID_HLOS;
	to[0].perm = GTA4L_WIFI_SCM_PERM_RW;
	to[1].vmid = GTA4L_WIFI_VMID_MSS_MSA;
	to[1].perm = GTA4L_WIFI_SCM_PERM_RW;
	to[2].vmid = GTA4L_WIFI_VMID_NAV;
	to[2].perm = GTA4L_WIFI_SCM_PERM_RW;
	to[3].vmid = 0x18u;
	to[3].perm = GTA4L_WIFI_SCM_PERM_RW;
	CHECK_EQ(gta4l_wifi_scm_assign_mem(page, 0x12340000ull,
	    0x4a800000ull, 0x200000ull, from, 1u, to, 3u, &call),
	    GTA4L_WIFI_OK);
	CHECK_EQ(call.function, 0x42000c16ull);
	CHECK_EQ(call.arginfo, 0x1117u);
	CHECK_EQ(call.args[0], 0x12340040ull);
	CHECK_EQ(call.args[1], 16u);
	CHECK_EQ(call.args[2], 0x12340000ull);
	CHECK_EQ(call.args[3], 0x12340100ull);
	CHECK_EQ(get32(page + 0u), 3u);
	CHECK_EQ(get32(page + 64u), 0x4a800000u);
	CHECK_EQ(get32(page + 68u), 0u);
	CHECK_EQ(get32(page + 72u), 0x200000u);
	CHECK_EQ(get32(page + 76u), 0u);
	CHECK_EQ(get32(page + 128u), 3u);
	CHECK_EQ(get32(page + 132u), 6u);
	CHECK_EQ(get32(page + 152u), 15u);
	CHECK_EQ(get32(page + 156u), 6u);
	CHECK_EQ(get32(page + 176u), 43u);
	CHECK_EQ(get32(page + 180u), 6u);
	CHECK_EQ(get32(page + 192u), 0u);
	CHECK_EQ(get32(page + 200u), 0u);
	CHECK_EQ(get32(page + 256u), 4u);
	CHECK_EQ(get32(page + 264u), 0x12340080u);
	CHECK_EQ(get32(page + 272u), 72u);
	CHECK_EQ(get32(page + 280u), 0u);
	CHECK_EQ(page[511], 0u);
	CHECK_EQ(gta4l_wifi_scm_assign_mem(page, 0x12340000ull,
	    0x4a800000ull, 0x200000ull, from, 1u, to, 4u, &call),
	    GTA4L_WIFI_OK);
	CHECK_EQ(get32(page + 200u), 0x18u);
	CHECK_EQ(get32(page + 256u), 4u);
	CHECK_EQ(get32(page + 272u), 96u);
	CHECK_EQ(gta4l_wifi_scm_assign_mem(page, 0x12340000ull,
	    0x4a800000ull, 0x200000ull, from, 5u, to, 3u, &call),
	    GTA4L_WIFI_FORMAT);
	CHECK_EQ(gta4l_wifi_scm_assign_mem(page, 0x12340004ull,
	    0x4a800000ull, 0x200000ull, from, 1u, to, 3u, &call),
	    GTA4L_WIFI_FORMAT);
	CHECK_EQ(gta4l_wifi_scm_assign_mem(page, 0x12340000ull,
	    0x4a800000ull, 0x200000ull, from, 1u, to, 5u, &call),
	    GTA4L_WIFI_FORMAT);
	CHECK_EQ(gta4l_wifi_scm_assign_mem(page, 0xffffffffffffffc0ull,
	    0x4a800000ull, 0x200000ull, from, 1u, to, 3u, &call),
	    GTA4L_WIFI_FORMAT);

	/* CAL_REPORT has an empty meta-data array TLV. */
	memset(message_bytes, 0, sizeof(message_bytes));
	length = gta4l_wifi_wlfw_cal_report(message_bytes,
	    sizeof(message_bytes), 42u);
	CHECK(length > 7u);
	CHECK_EQ(gta4l_wifi_qmi_parse(message_bytes, length, &message),
	    GTA4L_WIFI_OK);
	CHECK_EQ(message.type, GTA4L_WIFI_QMI_REQUEST);
	CHECK_EQ(message.transaction, 42u);
	CHECK_EQ(message.message_id, GTA4L_WIFI_WLFW_CAL_REPORT_REQ);
	{
		const uint8_t *tlv = NULL;
		uint16_t tlv_length = 0;

		CHECK_EQ(gta4l_wifi_qmi_tlv(&message, 0x01u, &tlv,
		    &tlv_length), GTA4L_WIFI_OK);
		CHECK_EQ(tlv_length, 1u);
		CHECK_EQ(tlv[0], 0u);
	}

	/* MSA info response parser validates the region inside the MSA. */
	gta4l_wifi_qmi_begin(&builder, message_bytes, sizeof(message_bytes),
	    GTA4L_WIFI_QMI_RESPONSE, 9u,
	    GTA4L_WIFI_WLFW_MSA_INFO_REQ);
	gta4l_wifi_qmi_add_tlv(&builder, 0x02u, result, 4u);
	region[0] = 1u;
	put64(region + 1u, GTA4L_WIFI_MSA_BASE + 0x1000u);
	put32(region + 9u, 0x2000u);
	region[13] = 0u;
	gta4l_wifi_qmi_add_tlv(&builder, 0x03u, region, sizeof(region));
	length = gta4l_wifi_qmi_finish(&builder);
	CHECK(length > 0u);
	CHECK_EQ(gta4l_wifi_qmi_parse(message_bytes, length, &message),
	    GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_wlfw_parse_msa_info(&message,
	    GTA4L_WIFI_MSA_BASE, GTA4L_WIFI_MSA_SIZE, regions, 2u,
	    &count), GTA4L_WIFI_OK);
	CHECK_EQ(count, 1u);
	CHECK_EQ(regions[0].address, GTA4L_WIFI_MSA_BASE + 0x1000u);
	CHECK_EQ(regions[0].size, 0x2000u);
	CHECK_EQ(regions[0].secure, 0u);
	/* Missing region TLV is accepted with zero regions. */
	gta4l_wifi_qmi_begin(&builder, message_bytes, sizeof(message_bytes),
	    GTA4L_WIFI_QMI_RESPONSE, 9u,
	    GTA4L_WIFI_WLFW_MSA_INFO_REQ);
	gta4l_wifi_qmi_add_tlv(&builder, 0x02u, result, 4u);
	length = gta4l_wifi_qmi_finish(&builder);
	CHECK_EQ(gta4l_wifi_qmi_parse(message_bytes, length, &message),
	    GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_wlfw_parse_msa_info(&message,
	    GTA4L_WIFI_MSA_BASE, GTA4L_WIFI_MSA_SIZE, regions, 2u,
	    &count), GTA4L_WIFI_OK);
	CHECK_EQ(count, 0u);
	/* Region outside the MSA is rejected. */
	gta4l_wifi_qmi_begin(&builder, message_bytes, sizeof(message_bytes),
	    GTA4L_WIFI_QMI_RESPONSE, 9u,
	    GTA4L_WIFI_WLFW_MSA_INFO_REQ);
	gta4l_wifi_qmi_add_tlv(&builder, 0x02u, result, 4u);
	region[0] = 1u;
	put64(region + 1u, GTA4L_WIFI_MSA_BASE + GTA4L_WIFI_MSA_SIZE);
	put32(region + 9u, 0x2000u);
	region[13] = 0u;
	gta4l_wifi_qmi_add_tlv(&builder, 0x03u, region, sizeof(region));
	length = gta4l_wifi_qmi_finish(&builder);
	CHECK_EQ(gta4l_wifi_qmi_parse(message_bytes, length, &message),
	    GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_wlfw_parse_msa_info(&message,
	    GTA4L_WIFI_MSA_BASE, GTA4L_WIFI_MSA_SIZE, regions, 2u,
	    &count), GTA4L_WIFI_FORMAT);
}


static void
test_glink_wrap_and_intent_req(void)
{
	static uint8_t memory_bytes[0x10000];
	static uint8_t intent_a[1024];
	static uint8_t intent_b[1024];
	uint8_t *intent_buffers[2];
	uint32_t intent_sizes[2];
	struct test_glink_mem memory;
	struct gta4l_wifi_glink_io io;
	struct gta4l_wifi_glink glink;
	uint8_t message[64];

	memset(memory_bytes, 0, sizeof(memory_bytes));
	memset(&memory, 0, sizeof(memory));
	memory.mem = memory_bytes;
	memory.bytes = sizeof(memory_bytes);
	memset(&io, 0, sizeof(io));
	io.context = &memory;
	io.read32 = test_glink_read32;
	io.write32 = test_glink_write32;
	io.barrier = test_glink_barrier;
	io.kick = test_glink_kick;
	memset(&glink, 0, sizeof(glink));
	CHECK_EQ(gta4l_wifi_glink_init(&glink, &io, 0x1000u, 0x2000u,
	    0x4000u, 0x6000u, 0x4000u), GTA4L_WIFI_OK);
	intent_buffers[0] = intent_a;
	intent_buffers[1] = intent_b;
	intent_sizes[0] = sizeof(intent_a);
	intent_sizes[1] = sizeof(intent_b);
	CHECK_EQ(gta4l_wifi_glink_config_intents(&glink, intent_buffers,
	    intent_sizes, 2u), GTA4L_WIFI_OK);
	glink.reserved = 1u;
	CHECK_EQ(gta4l_wifi_glink_start(&glink), GTA4L_WIFI_OK);
	/* Complete version/open handshake, then check only one intent advertised. */
	memset(message, 0, sizeof(message));
	put16(message + 0u, GTA4L_WIFI_GLINK_CMD_VERSION);
	put16(message + 2u, 1u);
	put32(message + 4u, GTA4L_WIFI_GLINK_FEATURE_REUSE);
	test_glink_push_rx(&memory, &glink, message, 8u);
	CHECK_EQ(gta4l_wifi_glink_poll(&glink), GTA4L_WIFI_OK);
	memset(message, 0, sizeof(message));
	put16(message + 0u, GTA4L_WIFI_GLINK_CMD_OPEN);
	put16(message + 2u, 5u);
	put32(message + 4u, 7u);
	memcpy(message + 8u, "IPCRTR\0", 7u);
	test_glink_push_rx(&memory, &glink, message, 16u);
	CHECK_EQ(gta4l_wifi_glink_poll(&glink), GTA4L_WIFI_OK);
	memset(message, 0, sizeof(message));
	put16(message + 0u, GTA4L_WIFI_GLINK_CMD_OPEN_ACK);
	put16(message + 2u, 1u);
	test_glink_push_rx(&memory, &glink, message, 8u);
	CHECK_EQ(gta4l_wifi_glink_poll(&glink), GTA4L_WIFI_OK);
	CHECK_EQ(glink.channel_up, 1u);
	CHECK_EQ(glink.local[0].id, 1u);
	CHECK_EQ(glink.local[1].id, 0u);
	/* RX_INTENT_REQ crossing the RX FIFO wrap boundary grants the reserve. */
	put32(memory_bytes + 0x1000u + 8u, 0x3ffcu);
	put32(memory_bytes + 0x1000u + 12u, 0x3ffcu);
	memset(message, 0, sizeof(message));
	put16(message + 0u, GTA4L_WIFI_GLINK_CMD_RX_INTENT_REQ);
	put16(message + 2u, 5u);
	put32(message + 4u, 512u);
	test_glink_push_rx(&memory, &glink, message, 8u);
	CHECK_EQ(gta4l_wifi_glink_poll(&glink), GTA4L_WIFI_OK);
	CHECK_EQ(glink.local[1].id, 2u);
	CHECK_EQ(get32(memory_bytes + 0x1000u + 8u), 4u);
	CHECK_EQ(glink.rx_errors, 0u);
}

struct test_glink_live {
	struct test_glink_mem *memory;
	struct gta4l_wifi_glink *glink;
	uint32_t remaining;
};

static uint32_t
test_glink_live_read32(void *context, uint32_t offset)
{
	struct test_glink_live *live = context;

	return test_glink_read32(live->memory, offset);
}

static void
test_glink_live_write32(void *context, uint32_t offset, uint32_t value)
{
	struct test_glink_live *live = context;

	test_glink_write32(live->memory, offset, value);
}

static void
test_glink_live_barrier(void *context)
{
	(void)context;
}

static void
test_glink_live_kick(void *context)
{
	struct test_glink_live *live = context;
	uint8_t message[8];

	live->memory->kicks++;
	if (live->remaining == 0u) {
		return;
	}
	live->remaining--;
	memset(message, 0, sizeof(message));
	put16(message + 0u, GTA4L_WIFI_GLINK_CMD_READ_NOTIF);
	test_glink_push_rx(live->memory, live->glink, message, 8u);
}

static void
test_glink_regressions(void)
{
	static uint8_t memory_bytes[0x10000];
	static uint8_t intent[1024];
	uint8_t *intent_buffers[1];
	uint32_t intent_sizes[1];
	struct test_glink_mem memory;
	struct gta4l_wifi_glink_io io;
	struct gta4l_wifi_glink glink;
	struct test_glink_sink sink;
	struct test_glink_live live;
	struct gta4l_wifi_glink_io live_io;
	uint8_t message[64];
	const uint8_t *sent;
	size_t i;

	/* Channel routing and CLOSE use the remote channel id. */
	memset(memory_bytes, 0, sizeof(memory_bytes));
	memset(&memory, 0, sizeof(memory));
	memory.mem = memory_bytes;
	memory.bytes = sizeof(memory_bytes);
	memset(&io, 0, sizeof(io));
	io.context = &memory;
	io.read32 = test_glink_read32;
	io.write32 = test_glink_write32;
	io.barrier = test_glink_barrier;
	io.kick = test_glink_kick;
	memset(&glink, 0, sizeof(glink));
	CHECK_EQ(gta4l_wifi_glink_init(&glink, &io, 0x1000u, 0x2000u,
	    0x4000u, 0x6000u, 0x4000u), GTA4L_WIFI_OK);
	intent_buffers[0] = intent;
	intent_sizes[0] = sizeof(intent);
	CHECK_EQ(gta4l_wifi_glink_config_intents(&glink, intent_buffers,
	    intent_sizes, 1u), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_glink_start(&glink), GTA4L_WIFI_OK);
	memset(message, 0, sizeof(message));
	put16(message + 0u, GTA4L_WIFI_GLINK_CMD_OPEN);
	put16(message + 2u, 5u);
	put32(message + 4u, 7u);
	memcpy(message + 8u, "IPCRTR\0", 7u);
	test_glink_push_rx(&memory, &glink, message, 16u);
	CHECK_EQ(gta4l_wifi_glink_poll(&glink), GTA4L_WIFI_OK);
	CHECK_EQ(glink.rcid, 5u);
	memset(message, 0, sizeof(message));
	put16(message + 0u, GTA4L_WIFI_GLINK_CMD_OPEN_ACK);
	put16(message + 2u, 1u);
	test_glink_push_rx(&memory, &glink, message, 8u);
	CHECK_EQ(gta4l_wifi_glink_poll(&glink), GTA4L_WIFI_OK);
	CHECK_EQ(glink.channel_up, 1u);

	/* Wrong-channel INTENT is ignored. */
	memset(message, 0, sizeof(message));
	put16(message + 0u, GTA4L_WIFI_GLINK_CMD_INTENT);
	put16(message + 2u, 9u);
	put32(message + 4u, 1u);
	put32(message + 8u, 1024u);
	put32(message + 12u, 77u);
	test_glink_push_rx(&memory, &glink, message, 16u);
	CHECK_EQ(gta4l_wifi_glink_poll(&glink), GTA4L_WIFI_OK);
	CHECK_EQ(glink.remote[0].valid, 0u);
	CHECK_EQ(glink.rx_errors, 1u);
	/* Correct-channel INTENT is accepted. */
	put16(message + 2u, 5u);
	test_glink_push_rx(&memory, &glink, message, 16u);
	CHECK_EQ(gta4l_wifi_glink_poll(&glink), GTA4L_WIFI_OK);
	CHECK_EQ(glink.remote[0].valid, 1u);
	CHECK_EQ(glink.remote[0].id, 77u);

	/* A larger remote intent replaces an idle smaller one when full. */
	for (i = 0u; i < GTA4L_WIFI_GLINK_MAX_REMOTE_INTENTS; i++) {
		glink.remote[i].valid = 1u;
		glink.remote[i].busy = 0u;
		glink.remote[i].size = 128u;
		glink.remote[i].id = 100u + (uint32_t)i;
	}
	memset(message, 0, sizeof(message));
	put16(message + 0u, GTA4L_WIFI_GLINK_CMD_INTENT);
	put16(message + 2u, 5u);
	put32(message + 4u, 1u);
	put32(message + 8u, 4096u);
	put32(message + 12u, 200u);
	test_glink_push_rx(&memory, &glink, message, 16u);
	CHECK_EQ(gta4l_wifi_glink_poll(&glink), GTA4L_WIFI_OK);
	CHECK_EQ(glink.remote[0].size, 4096u);
	CHECK_EQ(glink.remote[0].id, 200u);
	CHECK_EQ(glink.rx_errors, 1u);

	/* Wrong-channel DATA is dropped without touching the data callback. */
	memset(&sink, 0, sizeof(sink));
	glink.data_cb = test_glink_data_cb;
	glink.data_context = &sink;
	memset(message, 0, sizeof(message));
	put16(message + 0u, GTA4L_WIFI_GLINK_CMD_TX_DATA);
	put16(message + 2u, 9u);
	put32(message + 4u, glink.local[0].id);
	put32(message + 8u, 1u);
	put32(message + 12u, 0u);
	message[16] = 'X';
	test_glink_push_rx(&memory, &glink, message, 17u);
	CHECK_EQ(gta4l_wifi_glink_poll(&glink), GTA4L_WIFI_OK);
	CHECK_EQ(sink.calls, 0u);
	CHECK_EQ(glink.local[0].fill, 0u);
	/* Correct-channel DATA reaches the callback once. */
	put16(message + 2u, 5u);
	test_glink_push_rx(&memory, &glink, message, 17u);
	CHECK_EQ(gta4l_wifi_glink_poll(&glink), GTA4L_WIFI_OK);
	CHECK_EQ(sink.calls, 1u);
	CHECK_EQ(sink.length, 1u);
	CHECK_EQ(sink.data[0], 'X');

	/* Wrong-channel CLOSE is ignored; the remote id closes the channel. */
	memset(message, 0, sizeof(message));
	put16(message + 0u, GTA4L_WIFI_GLINK_CMD_CLOSE);
	put16(message + 2u, 1u);
	test_glink_push_rx(&memory, &glink, message, 8u);
	CHECK_EQ(gta4l_wifi_glink_poll(&glink), GTA4L_WIFI_OK);
	CHECK_EQ(glink.channel_up, 1u);
	put16(message + 2u, 5u);
	test_glink_push_rx(&memory, &glink, message, 8u);
	CHECK_EQ(gta4l_wifi_glink_poll(&glink), GTA4L_WIFI_OK);
	CHECK_EQ(glink.channel_up, 0u);

	/* A full TX FIFO keeps the OPEN reply and our OPEN in order. */
	memset(memory_bytes, 0, sizeof(memory_bytes));
	memset(&memory, 0, sizeof(memory));
	memory.mem = memory_bytes;
	memory.bytes = sizeof(memory_bytes);
	memset(&glink, 0, sizeof(glink));
	CHECK_EQ(gta4l_wifi_glink_init(&glink, &io, 0x1000u, 0x2000u,
	    0x4000u, 0x6000u, 0x4000u), GTA4L_WIFI_OK);
	intent_buffers[0] = intent;
	intent_sizes[0] = sizeof(intent);
	CHECK_EQ(gta4l_wifi_glink_config_intents(&glink, intent_buffers,
	    intent_sizes, 1u), GTA4L_WIFI_OK);
	CHECK_EQ(gta4l_wifi_glink_start(&glink), GTA4L_WIFI_OK);
	put32(memory_bytes + 0x1000u + 0u, 16u);
	memset(message, 0, sizeof(message));
	put16(message + 0u, GTA4L_WIFI_GLINK_CMD_OPEN);
	put16(message + 2u, 5u);
	put32(message + 4u, 7u);
	memcpy(message + 8u, "IPCRTR\0", 7u);
	test_glink_push_rx(&memory, &glink, message, 16u);
	CHECK_EQ(gta4l_wifi_glink_poll(&glink), GTA4L_WIFI_AGAIN);
	CHECK_EQ(glink.remote_open_seen, 1u);
	CHECK_EQ(glink.local_open_sent, 1u);
	CHECK_EQ(glink.pending_count, 2u);
	CHECK_EQ(get32(memory_bytes + 0x1000u + 4u), 8u);
	put32(memory_bytes + 0x1000u + 0u, 8u);
	CHECK_EQ(gta4l_wifi_glink_poll(&glink), GTA4L_WIFI_OK);
	CHECK_EQ(glink.pending_count, 0u);
	sent = memory_bytes + 0x2000u + 8u;
	CHECK_EQ(get16(sent + 0u), GTA4L_WIFI_GLINK_CMD_OPEN_ACK);
	CHECK_EQ(get16(sent + 2u), 5u);
	sent = memory_bytes + 0x2000u + 16u;
	CHECK_EQ(get16(sent + 0u), GTA4L_WIFI_GLINK_CMD_OPEN);
	CHECK_EQ(get16(sent + 2u), 1u);
	CHECK(memcmp(sent + 8u, "IPCRTR\0", 7u) == 0);
	CHECK_EQ(get32(memory_bytes + 0x1000u + 4u), 32u);

	/* One poll is bounded even when the peer keeps RX non-empty. */
	memset(memory_bytes, 0, sizeof(memory_bytes));
	memset(&memory, 0, sizeof(memory));
	memory.mem = memory_bytes;
	memory.bytes = sizeof(memory_bytes);
	memset(&glink, 0, sizeof(glink));
	CHECK_EQ(gta4l_wifi_glink_init(&glink, &io, 0x1000u, 0x2000u,
	    0x4000u, 0x6000u, 0x4000u), GTA4L_WIFI_OK);
	live.memory = &memory;
	live.glink = &glink;
	live.remaining = 1000u;
	memset(&live_io, 0, sizeof(live_io));
	live_io.context = &live;
	live_io.read32 = test_glink_live_read32;
	live_io.write32 = test_glink_live_write32;
	live_io.barrier = test_glink_live_barrier;
	live_io.kick = test_glink_live_kick;
	CHECK_EQ(gta4l_wifi_glink_init(&glink, &live_io, 0x1000u,
	    0x2000u, 0x4000u, 0x6000u, 0x4000u), GTA4L_WIFI_OK);
	memset(message, 0, sizeof(message));
	put16(message + 0u, GTA4L_WIFI_GLINK_CMD_READ_NOTIF);
	test_glink_push_rx(&memory, &glink, message, 8u);
	CHECK_EQ(gta4l_wifi_glink_poll(&glink), GTA4L_WIFI_OK);
	CHECK_EQ(memory.kicks, 64u);
}

/* Deterministic malformed-input sweep under ASan/UBSan. */
static void
test_fuzz(void)
{
	uint32_t rng = 0x13579bdfu;
	uint8_t data[256];
	struct gta4l_wifi_glink_header glink;
	const uint8_t *payload = NULL;
	size_t payload_length = 0;
	struct gta4l_wifi_qrtr_header qrtr;
	struct gta4l_wifi_qmi_message qmi;
	struct gta4l_wifi_smem_layout layout;
	struct gta4l_wifi_smem_item item;
	struct gta4l_wifi_smp2p_state smp;
	struct smem_buffer buffer;
	struct gta4l_wifi_smem_reader reader;
	unsigned int iteration;

	for (iteration = 0; iteration < 2000u; iteration++) {
		size_t length = fuzz_next(&rng) % sizeof(data);
		size_t i;
		int status;

		for (i = 0; i < length; i++) {
			data[i] = (uint8_t)fuzz_next(&rng);
		}
		status = gta4l_wifi_glink_parse(data, length, &glink,
		    &payload, &payload_length);
		if (status == GTA4L_WIFI_OK) {
			CHECK(length >= GTA4L_WIFI_GLINK_HEADER_SIZE);
			CHECK(payload_length == length -
			    GTA4L_WIFI_GLINK_HEADER_SIZE);
		}
		status = gta4l_wifi_qrtr_parse(data, length, &qrtr,
		    &payload, &payload_length);
		if (status == GTA4L_WIFI_OK) {
			CHECK(length >= GTA4L_WIFI_QRTR_HEADER_SIZE);
			CHECK(payload_length <=
			    length - GTA4L_WIFI_QRTR_HEADER_SIZE);
		}
		status = gta4l_wifi_qmi_parse(data, length, &qmi);
		if (status == GTA4L_WIFI_OK) {
			CHECK(length >= GTA4L_WIFI_QMI_HEADER_SIZE);
			CHECK(qmi.length == length -
			    GTA4L_WIFI_QMI_HEADER_SIZE);
		}
		/* Random QMI TLV lookup and capability parses. */
		if (gta4l_wifi_qmi_parse(data, length, &qmi) ==
		    GTA4L_WIFI_OK) {
			uint16_t remote_error = 0;
			uint16_t tlv_length = 0;
			struct gta4l_wifi_capability cap;

			(void)gta4l_wifi_qmi_tlv(&qmi, 0x10u, &payload,
			    &tlv_length);
			(void)gta4l_wifi_qmi_response(&qmi, qmi.transaction,
			    qmi.message_id, &remote_error);
			(void)gta4l_wifi_wlfw_parse_cap(&qmi, &cap);
		}
		/* Random bytes in the SMEM item parser. */
		memset(&buffer, 0, sizeof(buffer));
		buffer.data = data;
		buffer.bytes = (uint32_t)length;
		reader.context = &buffer;
		reader.bytes = (uint32_t)length;
		reader.read = smem_read_callback;
		if (length >= GTA4L_WIFI_SMEM_TOC_SIZE) {
			(void)gta4l_wifi_smem_parse_layout(&reader,
			    &layout);
		}
		item.offset = 0u;
		item.bytes = (uint32_t)length;
		(void)gta4l_wifi_smp2p_parse_inbound(&reader, &item,
		    &smp);
	}
	(void)smp;
	(void)layout;
}


static void
test_w4_smmu_htc_wmi(void)
{
	struct gta4l_wifi_smmu_config sc;
	uint8_t desc[16];
	uint8_t buf[2048];
	uint8_t mac[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
	uint8_t credits8[GTA4L_WIFI_HTC_MAX_ENDPOINTS];
	int32_t credits[GTA4L_WIFI_HTC_MAX_ENDPOINTS];
	struct gta4l_wifi_htc_ready ready;
	struct gta4l_wifi_htc_connect connect;
	struct gta4l_wifi_htc_rx_info rx;
	struct gta4l_wifi_wmi_service_ready srv;
	struct gta4l_wifi_wmi_mem_chunk chunks[2];
	struct gta4l_wifi_wmi_ready_event wev;
	struct gta4l_wifi_wmi_scan_event sev;
	struct gta4l_wifi_wmi_chan_info cinfo;
	struct gta4l_wifi_wmi_mgmt_rx mgmt;
	uint8_t service_ready[256];
	uint8_t service_avail[32];
	uint8_t rx_packet[32];
	uint8_t ring[16 * 8];
	uint8_t index[4];
	uint8_t major = 0, minor = 0;
	uint16_t length = 0;
	uint32_t event_id = 0;
	const uint8_t *payload = NULL;
	uint32_t payload_length = 0;
	uint8_t ul = 0, dl = 0;
	size_t n, i, at;

	/* SMMU stage-1 context-bank programming values. */
	CHECK_EQ(gta4l_wifi_smmu_config_build(&sc, 5u, 4u, 0x50001000u),
	    GTA4L_WIFI_OK);
	CHECK_EQ(sc.cbar, 0x0001f300u);
	CHECK_EQ(sc.cba2r, 1u);
	CHECK_EQ(sc.tcr, 0x0080351cu);
	CHECK_EQ(sc.tcr2, 0x00038011u);
	CHECK_EQ(sc.mair0, 0xf404ff44u);
	CHECK_EQ(sc.mair1, 0u);
	CHECK_EQ(sc.sctlr, 0x00000067u);
	CHECK((sc.sctlr & GTA4L_WIFI_SMMU_SCTLR_M) != 0u);
	CHECK((0x400u & GTA4L_WIFI_SMMU_FSR_FAULT) == 0u);
	CHECK((0x3feu & GTA4L_WIFI_SMMU_FSR_FAULT) != 0u);
	CHECK_EQ(sc.smr, 0x800101a0u);
	CHECK_EQ(sc.s2cr, 4u);
	CHECK_EQ(sc.ttbr0, 0x0004000050001000ull);
	CHECK(gta4l_wifi_smmu_smr_matches(sc.smr, 0x01a0u) == 1);
	CHECK(gta4l_wifi_smmu_smr_matches(sc.smr, 0x01a1u) == 1);
	CHECK(gta4l_wifi_smmu_smr_matches(sc.smr, 0x01a2u) == 0);
	CHECK_EQ(gta4l_wifi_smmu_config_build(&sc, 128u, 4u, 0x50001000u),
	    GTA4L_WIFI_FORMAT);
	CHECK_EQ(gta4l_wifi_smmu_config_build(&sc, 5u, 128u, 0x50001000u),
	    GTA4L_WIFI_FORMAT);
	CHECK_EQ(gta4l_wifi_smmu_config_build(&sc, 5u, 4u, 0x50001001u),
	    GTA4L_WIFI_FORMAT);
	CHECK_EQ(gta4l_wifi_smmu_config_build(&sc, 5u, 4u, 0u),
	    GTA4L_WIFI_FORMAT);
	CHECK_EQ(gta4l_wifi_smmu_config_build(NULL, 5u, 4u, 0x50001000u),
	    GTA4L_WIFI_FORMAT);

	/* CE host table and HTC service map. */
	CHECK_EQ(gta4l_wifi_ce_host_cfg_count, 12u);
	CHECK_EQ(gta4l_wifi_ce_host_cfg[0].src_n, 16u);
	CHECK_EQ(gta4l_wifi_ce_host_cfg[1].dst_n, 512u);
	CHECK_EQ(gta4l_wifi_ce_host_cfg[4].flags,
	    GTA4L_WIFI_CE_ATTR_DIS_INTR);
	CHECK_EQ(gta4l_wifi_ce_host_cfg[6].src_n, 0u);
	CHECK_EQ(gta4l_wifi_htc_service_map(0x0100u, &ul, &dl),
	    GTA4L_WIFI_OK);
	CHECK(dl == 2u && ul == 3u);
	CHECK_EQ(gta4l_wifi_htc_service_map(0x0300u, &ul, &dl),
	    GTA4L_WIFI_OK);
	CHECK(dl == 1u && ul == 4u);
	CHECK_EQ(gta4l_wifi_htc_service_map(0x0001u, &ul, &dl),
	    GTA4L_WIFI_OK);
	CHECK(dl == 2u && ul == 0u);
	CHECK_EQ(gta4l_wifi_htc_service_map(0x0600u, &ul, &dl),
	    GTA4L_WIFI_UNSUPPORTED);
	CHECK_EQ(gta4l_wifi_htc_service_map(0x1234u, &ul, &dl),
	    GTA4L_WIFI_UNSUPPORTED);
	CHECK_EQ(gta4l_wifi_htc_service_map(0x0100u, NULL, &dl),
	    GTA4L_WIFI_FORMAT);

	gta4l_wifi_ce_desc_build(desc, 0xa0001234u, 0x123u, 0x20u, 0);
	CHECK_EQ(get32(desc), 0xa0001234u);
	CHECK_EQ(get32(desc + 4), 0u);
	CHECK_EQ(get16(desc + 8), 0x123u);
	CHECK_EQ(get16(desc + 10), 0x20u);
	CHECK_EQ(get32(desc + 12), 0u);
	gta4l_wifi_ce_desc_build(desc, 0xa0001234u, 0x123u, 1u, 1);
	CHECK_EQ(get32(desc + 4), GTA4L_WIFI_CE_DESC_HIGH_GATHER);
	CHECK_EQ(get16(desc + 10), 1u);

	/* HTC READY, connect request/response, send header and RX trailer. */
	memset(buf, 0, sizeof(buf));
	put16(buf, GTA4L_WIFI_HTC_MSG_READY);
	put16(buf + 2, 10u);
	put16(buf + 4, 512u);
	buf[6] = 9u;
	buf[8] = 2u;
	buf[9] = 40u;
	put16(buf + 10, 0x1234u);
	CHECK_EQ(gta4l_wifi_htc_parse_ready(buf, 12u, &ready),
	    GTA4L_WIFI_OK);
	CHECK_EQ(ready.credit_count, 10u);
	CHECK_EQ(ready.credit_size, 512u);
	CHECK_EQ(ready.max_endpoints, 9u);
	CHECK_EQ(ready.extended, 1u);
	CHECK_EQ(ready.version, 2u);
	CHECK_EQ(ready.bundle, 32u);
	CHECK_EQ(ready.alt_credit_size, 0x234u);
	CHECK_EQ(gta4l_wifi_htc_parse_ready(buf, 8u, &ready),
	    GTA4L_WIFI_OK);
	CHECK_EQ(ready.extended, 0u);
	CHECK_EQ(gta4l_wifi_htc_parse_ready(buf, 7u, &ready),
	    GTA4L_WIFI_FORMAT);
	put16(buf + 4, 0u);
	CHECK_EQ(gta4l_wifi_htc_parse_ready(buf, 12u, &ready),
	    GTA4L_WIFI_FORMAT);

	CHECK_EQ(gta4l_wifi_htc_build_connect(buf, sizeof(buf), 0x0300u, 1u),
	    8u);
	CHECK_EQ(buf[0], 2u);
	CHECK_EQ(get16(buf + 2), 0x0300u);
	CHECK_EQ(get16(buf + 4), 0x0008u);
	CHECK_EQ(gta4l_wifi_htc_build_connect(buf, sizeof(buf), 0x0100u, 1u),
	    8u);
	CHECK_EQ(get16(buf + 4), 0x0100u);
	CHECK_EQ(gta4l_wifi_htc_build_connect(buf, 7u, 0x0100u, 1u), 0u);
	CHECK_EQ(gta4l_wifi_htc_build_setup_complete(buf, sizeof(buf)), 12u);
	CHECK_EQ(buf[0], 5u);
	CHECK_EQ(buf[1], 0u);

	put16(buf, GTA4L_WIFI_HTC_MSG_CONNECT_SERVICE_RESP);
	put16(buf + 2, 0x0100u);
	buf[4] = 0u;
	buf[5] = 2u;
	put16(buf + 6, 2048u);
	CHECK_EQ(gta4l_wifi_htc_parse_connect(buf, 8u, 0x0100u, &connect),
	    GTA4L_WIFI_OK);
	CHECK_EQ(connect.status, 0u);
	CHECK_EQ(connect.endpoint, 2u);
	CHECK_EQ(connect.max_len, 2048u);
	CHECK_EQ(gta4l_wifi_htc_parse_connect(buf, 8u, 0x0300u, &connect),
	    GTA4L_WIFI_FORMAT);
	CHECK_EQ(gta4l_wifi_htc_parse_connect(buf, 7u, 0x0100u, &connect),
	    GTA4L_WIFI_FORMAT);

	n = gta4l_wifi_htc_build_send(buf, sizeof(buf), 1u,
	    GTA4L_WIFI_HTC_FLAG_NEED_CREDIT_UPDATE, 7u,
	    (const uint8_t *)"WMI!", 4u);
	CHECK_EQ(n, 12u);
	CHECK_EQ(buf[0], 1u);
	CHECK_EQ(buf[1], 1u);
	CHECK_EQ(get16(buf + 2), 4u);
	CHECK_EQ(buf[5], 7u);
	CHECK(memcmp(buf + 8, "WMI!", 4u) == 0);
	CHECK_EQ(gta4l_wifi_htc_build_send(buf, sizeof(buf), 1u, 0u, 0u,
	    NULL, 2041u), 0u);
	CHECK_EQ(gta4l_wifi_htc_build_send(buf, 8u, 1u, 0u, 0u,
	    (const uint8_t *)"x", 1u), 0u);

	memset(rx_packet, 0, sizeof(rx_packet));
	rx_packet[0] = 1u;
	rx_packet[1] = GTA4L_WIFI_HTC_FLAG_TRAILER;
	put16(rx_packet + 2, 12u);
	rx_packet[4] = 8u;
	memcpy(rx_packet + 8, "ABCD", 4u);
	rx_packet[12] = 1u;
	rx_packet[13] = 4u;
	rx_packet[16] = 1u;
	rx_packet[17] = 3u;
	memset(credits, 0, sizeof(credits));
	CHECK_EQ(gta4l_wifi_htc_parse_rx(rx_packet, 20u, 9u, credits,
	    &rx), GTA4L_WIFI_OK);
	CHECK_EQ(rx.endpoint, 1u);
	CHECK_EQ(rx.trailer, 8u);
	CHECK_EQ(rx.payload_length, 4u);
	CHECK(memcmp(rx.payload, "ABCD", 4u) == 0);
	CHECK_EQ(credits[1], 3);
	CHECK_EQ(credits[0], 0);
	CHECK_EQ(gta4l_wifi_htc_parse_rx(rx_packet, 20u, 1u, credits,
	    &rx), GTA4L_WIFI_FORMAT);
	CHECK_EQ(gta4l_wifi_htc_parse_rx(rx_packet, 19u, 9u, credits,
	    &rx), GTA4L_WIFI_FORMAT);
	rx_packet[3] = 0xffu;
	CHECK_EQ(gta4l_wifi_htc_parse_rx(rx_packet, 20u, 9u, credits,
	    &rx), GTA4L_WIFI_FORMAT);
	rx_packet[3] = 0u;
	rx_packet[13] = 9u;
	CHECK_EQ(gta4l_wifi_htc_parse_rx(rx_packet, 20u, 9u, credits,
	    &rx), GTA4L_WIFI_FORMAT);
	/* No trailer: payload is the whole message. */
	rx_packet[1] = 0u;
	put16(rx_packet + 2, 4u);
	CHECK_EQ(gta4l_wifi_htc_parse_rx(rx_packet, 12u, 9u, credits,
	    &rx), GTA4L_WIFI_OK);
	CHECK_EQ(rx.payload_length, 4u);
	(void)credits8;

	/* WMI TLV lookup, event framing and the init command. */
	memset(buf, 0, sizeof(buf));
	at = 0u;
	put16(buf + at, 4u); put16(buf + at + 2, 0x11u);
	put32(buf + at + 4, 0x11223344u); at += 8u;
	put16(buf + at, 2u); put16(buf + at + 2, 0x11u);
	buf[at + 4] = 0xaa; buf[at + 5] = 0xbb; at += 4u + 4u;
	put16(buf + at, 4u); put16(buf + at + 2, 0x22u);
	put32(buf + at + 4, 0x55667788u); at += 8u;
	payload = gta4l_wifi_wmi_tlv(buf, (uint32_t)at, 0x11u, 0u, &length);
	CHECK(payload != NULL && length == 4u);
	CHECK_EQ(get32(payload), 0x11223344u);
	payload = gta4l_wifi_wmi_tlv(buf, (uint32_t)at, 0x11u, 1u, &length);
	CHECK(payload != NULL && length == 2u);
	CHECK_EQ(payload[0], 0xaau);
	CHECK_EQ(gta4l_wifi_wmi_tlv(buf, (uint32_t)at, 0x11u, 2u,
	    &length), NULL);
	CHECK(gta4l_wifi_wmi_tlv(buf, (uint32_t)at, 0x22u, 0u,
	    &length) != NULL);
	put16(buf + 0, 100u);
	CHECK_EQ(gta4l_wifi_wmi_tlv(buf, (uint32_t)at, 0x11u, 0u,
	    &length), NULL);
	put32(buf, 0xff003001u);
	CHECK_EQ(gta4l_wifi_wmi_event_id(buf, 4u, &event_id, &payload,
	    &payload_length), GTA4L_WIFI_OK);
	CHECK_EQ(event_id, 0x3001u);
	CHECK(payload == buf + 4u && payload_length == 0u);
	CHECK_EQ(gta4l_wifi_wmi_event_id(buf, 3u, &event_id, &payload,
	    &payload_length), GTA4L_WIFI_FORMAT);

	chunks[0].id = 0x55u;
	chunks[0].iova = 0xa0001000u;
	chunks[0].bytes = 0x200u;
	chunks[0].upper = 0x99u;
	chunks[1].id = 0x66u;
	chunks[1].iova = 0xa0002000u;
	chunks[1].bytes = 0x40u;
	chunks[1].upper = 0x77u;
	n = gta4l_wifi_wmi_build_init(buf, sizeof(buf), chunks, 2u,
	    1, 1, 0);
	CHECK_EQ(n, 260u);
	CHECK_EQ(get32(buf + 0), GTA4L_WIFI_WMI_CMD_INIT);
	CHECK_EQ(get16(buf + 4), 28u);
	CHECK_EQ(get16(buf + 6), GTA4L_WIFI_WMI_TLV_INIT_CMD);
	CHECK_EQ(get32(buf + 8), GTA4L_WIFI_WMI_ABI_VER0);
	CHECK_EQ(get32(buf + 12), GTA4L_WIFI_WMI_ABI_VER1);
	CHECK_EQ(get32(buf + 16), GTA4L_WIFI_WMI_ABI_NS0);
	CHECK_EQ(get32(buf + 20), GTA4L_WIFI_WMI_ABI_NS1);
	CHECK_EQ(get32(buf + 32), 2u);
	CHECK_EQ(get16(buf + 36), 176u);
	CHECK_EQ(get16(buf + 38), GTA4L_WIFI_WMI_TLV_RESOURCE_CFG);
	CHECK_EQ(get32(buf + 40), 4u);
	CHECK_EQ(get32(buf + 48), 4u);
	CHECK_EQ(get32(buf + 40 + 43 * 4),
	    (1u << 9) | (1u << 18));
	CHECK_EQ(get16(buf + 216), 40u);
	CHECK_EQ(get16(buf + 218), 18u);
	CHECK_EQ(get16(buf + 220), 16u);
	CHECK_EQ(get16(buf + 222), 76u);
	CHECK_EQ(get32(buf + 224), 0x55u);
	CHECK_EQ(get32(buf + 228), 0xa0001000u);
	CHECK_EQ(get32(buf + 232), 0x200u);
	CHECK_EQ(get32(buf + 236), 0u);
	CHECK_EQ(gta4l_wifi_wmi_build_init(buf, 239u, chunks, 2u,
	    1, 1, 0), 0u);
	CHECK_EQ(gta4l_wifi_wmi_build_init(buf, sizeof(buf), NULL, 1u,
	    1, 1, 0), 0u);
	CHECK_EQ(gta4l_wifi_wmi_build_init(buf, sizeof(buf), chunks, 17u,
	    1, 1, 0), 0u);

	n = gta4l_wifi_wmi_build_pdev_param(buf, sizeof(buf), 0x22u, 1u);
	CHECK_EQ(n, 20u);
	CHECK_EQ(get32(buf), GTA4L_WIFI_WMI_CMD_PDEV_SET_PARAM);
	CHECK_EQ(get16(buf + 4), 12u);
	CHECK_EQ(get16(buf + 6), 0x52u);
	CHECK_EQ(get32(buf + 12), 0x22u);
	CHECK_EQ(get32(buf + 16), 1u);
	CHECK_EQ(gta4l_wifi_wmi_build_pdev_param(buf, 19u, 0x22u, 1u), 0u);

	n = gta4l_wifi_wmi_build_regdomain(buf, sizeof(buf));
	CHECK_EQ(n, 32u);
	CHECK_EQ(get32(buf), GTA4L_WIFI_WMI_CMD_PDEV_SET_REGDOMAIN);
	CHECK_EQ(get16(buf + 4), 24u);
	CHECK_EQ(get32(buf + 12), 0x6cu);
	CHECK_EQ(get32(buf + 24), 0xffu);
	CHECK_EQ(get32(buf + 28), 0xffu);

	n = gta4l_wifi_wmi_build_scan_channel_list(buf, sizeof(buf));
	CHECK_EQ(n, 1080u);
	CHECK_EQ(get32(buf), GTA4L_WIFI_WMI_CMD_SCAN_CHAN_LIST);
	CHECK_EQ(get16(buf + 4), 4u);
	CHECK_EQ(get16(buf + 6), 0x4fu);
	CHECK_EQ(get32(buf + 8), 38u);
	CHECK_EQ(get16(buf + 12), (uint16_t)(38u * 28u));
	CHECK_EQ(get16(buf + 14), 0x12u);
	CHECK_EQ(get16(buf + 16), 24u);
	CHECK_EQ(get16(buf + 18), 0x50u);
	CHECK_EQ(get32(buf + 20), 2412u);
	CHECK_EQ(get32(buf + 32), 0x1801u);
	CHECK_EQ(get32(buf + 20 + 37 * 28), 5825u);
	CHECK_EQ(get32(buf + 20 + 37 * 28 + 12), 0x1880u);
	CHECK_EQ(gta4l_wifi_wmi_build_scan_channel_list(buf, 1079u), 0u);

	n = gta4l_wifi_wmi_build_vdev_create(buf, sizeof(buf), mac);
	CHECK_EQ(n, 28u);
	CHECK_EQ(get32(buf), GTA4L_WIFI_WMI_CMD_VDEV_CREATE);
	CHECK_EQ(get16(buf + 4), 20u);
	CHECK_EQ(get16(buf + 6), 0x56u);
	CHECK_EQ(get32(buf + 8), 0u);
	CHECK_EQ(get32(buf + 12), 2u);
	CHECK(memcmp(buf + 20, mac, 6u) == 0);
	CHECK_EQ(gta4l_wifi_wmi_build_vdev_create(buf, sizeof(buf), NULL), 0u);

	n = gta4l_wifi_wmi_build_start_scan(buf, sizeof(buf), 0x1234u);
	CHECK_EQ(n, 284u);
	CHECK_EQ(get32(buf), GTA4L_WIFI_WMI_CMD_START_SCAN);
	CHECK_EQ(get16(buf + 4), 100u);
	CHECK_EQ(get16(buf + 6), 0x4du);
	CHECK_EQ(get32(buf + 8), 0xa234u);
	CHECK_EQ(get32(buf + 8 + 14 * 4), 0x31u);
	CHECK_EQ(get16(buf + 108), (uint16_t)(38u * 4u));
	CHECK_EQ(get16(buf + 110), 0x10u);
	CHECK_EQ(get32(buf + 112), 2412u);
	CHECK_EQ(get16(buf + 264), 0u);
	CHECK_EQ(get16(buf + 266), 0x13u);
	CHECK_EQ(get16(buf + 268), 8u);
	CHECK_EQ(get16(buf + 270), 0x13u);
	CHECK_EQ(buf[272], 0xffu);
	CHECK_EQ(buf[278], 0u);
	CHECK_EQ(get16(buf + 280), 0u);
	CHECK_EQ(get16(buf + 282), 0x11u);
	CHECK_EQ(gta4l_wifi_wmi_build_start_scan(buf, 283u, 1u), 0u);

	/* Service ready, service available, ready and scan/mgmt events. */
	memset(service_ready, 0, sizeof(service_ready));
	at = 0u;
	put16(service_ready + at, 84u); put16(service_ready + at + 2, 32u);
	at += 4u;
	put32(service_ready + at + 0, 0x1234u);
	put32(service_ready + at + 4, GTA4L_WIFI_WMI_ABI_VER0);
	put32(service_ready + at + 8, 0u);
	put32(service_ready + at + 12, GTA4L_WIFI_WMI_ABI_NS0);
	put32(service_ready + at + 16, GTA4L_WIFI_WMI_ABI_NS1);
	put32(service_ready + at + 5 * 4, 0u);
	put32(service_ready + at + 6 * 4, 0u);
	put32(service_ready + at + 18 * 4, 1u);
	put32(service_ready + at + 19 * 4, 38u);
	put32(service_ready + at + 20 * 4, 0x12u);
	at += 84u;
	put16(service_ready + at, 36u); put16(service_ready + at + 2, 33u);
	at += 4u;
	put32(service_ready + at + 0, 0x406cu);
	put32(service_ready + at + 5 * 4, 1u);
	put32(service_ready + at + 6 * 4, 13u);
	put32(service_ready + at + 7 * 4, 36u);
	put32(service_ready + at + 8 * 4, 165u);
	at += 36u;
	put16(service_ready + at, 68u); put16(service_ready + at + 2, 16u);
	at += 4u;
	put32(service_ready + at + 16 * 4, 2u);
	at += 68u;
	put16(service_ready + at, 20u); put16(service_ready + at + 2, 18u);
	at += 4u;
	put16(service_ready + at, 16u); put16(service_ready + at + 2, 34u);
	put32(service_ready + at + 4, 7u);
	put32(service_ready + at + 8, 40u);
	put32(service_ready + at + 12, 4u);
	put32(service_ready + at + 16, 9u);
	at += 20u;
	CHECK_EQ(gta4l_wifi_wmi_parse_service_ready(service_ready, at, &srv),
	    GTA4L_WIFI_OK);
	CHECK_EQ(srv.abi_valid, 1u);
	CHECK_EQ(srv.rx_full_reorder, 1u);
	CHECK_EQ(srv.fw_build, 0x1234u);
	CHECK_EQ(srv.service_words, 17u);
	CHECK_EQ(srv.num_mem_requests, 1u);
	CHECK_EQ(srv.scan_channels, 38u);
	CHECK_EQ(srv.board_id, 0x12u);
	CHECK_EQ(srv.regdomain, 0x406cu);
	CHECK_EQ(srv.reg_2g_low, 1u);
	CHECK_EQ(srv.reg_2g_high, 13u);
	CHECK_EQ(srv.reg_5g_low, 36u);
	CHECK_EQ(srv.reg_5g_high, 165u);
	CHECK_EQ(srv.requests[0].id, 7u);
	CHECK_EQ(srv.requests[0].unit_size, 40u);
	CHECK_EQ(srv.requests[0].flags, 4u);
	CHECK_EQ(srv.requests[0].units, 34u);
	/* Corrupt ABI version: parse succeeds but reports abi_valid=0. */
	put32(service_ready + 4 + 4, 0x02000000u);
	CHECK_EQ(gta4l_wifi_wmi_parse_service_ready(service_ready, at, &srv),
	    GTA4L_WIFI_OK);
	CHECK_EQ(srv.abi_valid, 0u);
	CHECK_EQ(gta4l_wifi_wmi_parse_service_ready(service_ready, 83u,
	    &srv), GTA4L_WIFI_FORMAT);

	memset(service_avail, 0, sizeof(service_avail));
	put16(service_avail + 0, 16u);
	put16(service_avail + 2, 0u);
	put32(service_avail + 4, 2u);
	put32(service_avail + 8, 0u);
	put32(service_avail + 12, (1u << 14) | (1u << 19));
	{
		int ack = 0, ext = 0;
		CHECK_EQ(gta4l_wifi_wmi_parse_service_available(service_avail,
		    20u, &ack, &ext), GTA4L_WIFI_OK);
		CHECK_EQ(ack, 1);
		CHECK_EQ(ext, 1);
		put32(service_avail + 12, 0u);
		CHECK_EQ(gta4l_wifi_wmi_parse_service_available(service_avail,
		    20u, &ack, &ext), GTA4L_WIFI_OK);
		CHECK_EQ(ack, 0);
		CHECK_EQ(ext, 0);
		CHECK_EQ(gta4l_wifi_wmi_parse_service_available(service_avail,
		    19u, &ack, &ext), GTA4L_WIFI_FORMAT);
	}

	memset(buf, 0, sizeof(buf));
	put16(buf, 36u); put16(buf + 2, GTA4L_WIFI_WMI_TLV_READY);
	put32(buf + 4, 0x77u);
	put32(buf + 8, 1u);
	put32(buf + 36, 0u);
	CHECK_EQ(gta4l_wifi_wmi_parse_ready(buf, 40u, &wev),
	    GTA4L_WIFI_OK);
	CHECK_EQ(wev.sw_version, 0x77u);
	CHECK_EQ(wev.abi_version, 1u);
	CHECK_EQ(wev.status, 0u);
	CHECK_EQ(gta4l_wifi_wmi_parse_ready(buf, 39u, &wev),
	    GTA4L_WIFI_FORMAT);

	put16(buf, 24u); put16(buf + 2, 0x24u);
	put32(buf + 4, 2u);
	put32(buf + 8, 0u);
	put32(buf + 12, 2437u);
	CHECK_EQ(gta4l_wifi_wmi_parse_scan_event(buf, 28u, &sev),
	    GTA4L_WIFI_OK);
	CHECK_EQ(sev.type, 2u);
	CHECK_EQ(sev.reason, 0u);
	CHECK_EQ(sev.mhz, 2437u);
	CHECK_EQ(gta4l_wifi_wmi_parse_scan_event(buf, 27u, &sev),
	    GTA4L_WIFI_FORMAT);

	put16(buf, 24u); put16(buf + 2, 0x26u);
	put32(buf + 16, (uint32_t)-95);
	put32(buf + 20, 10u);
	put32(buf + 24, 100u);
	CHECK_EQ(gta4l_wifi_wmi_parse_chan_info(buf, 28u, &cinfo),
	    GTA4L_WIFI_OK);
	CHECK_EQ(cinfo.noise, -95);
	CHECK_EQ(cinfo.clear, 10u);
	CHECK_EQ(cinfo.cycles, 100u);
	CHECK_EQ(gta4l_wifi_wmi_parse_chan_info(buf, 27u, &cinfo),
	    GTA4L_WIFI_FORMAT);

	memset(buf, 0, sizeof(buf));
	at = 0u;
	put16(buf + at, 24u); put16(buf + at + 2, 0x2cu); at += 4u;
	put32(buf + at + 0, 36u);
	put32(buf + at + 4, 42u);
	put32(buf + at + 16, 40u);
	put32(buf + at + 20, 0u);
	at += 24u;
	put16(buf + at, 40u); put16(buf + at + 2, 0x11u); at += 4u;
	buf[at + 0] = 0x80u;
	buf[at + 16] = 0x02u; buf[at + 17] = 0xaa;
	put16(buf + at + 32, 100u);
	put16(buf + at + 34, 0x0401u);
	at += 40u;
	CHECK_EQ(gta4l_wifi_wmi_parse_mgmt_rx(buf, at, &mgmt),
	    GTA4L_WIFI_OK);
	CHECK_EQ(mgmt.channel, 36u);
	CHECK_EQ(mgmt.snr, 42u);
	CHECK_EQ(mgmt.frame_length, 40u);
	CHECK_EQ(mgmt.frame_bytes, 40u);
	CHECK_EQ(mgmt.status, 0u);
	CHECK_EQ(mgmt.frame_type, 0x80u);
	CHECK_EQ(mgmt.beacon_interval, 100u);
	CHECK_EQ(mgmt.capability, 0x0401u);
	CHECK(mgmt.bssid == mgmt.frame + 16u && mgmt.bssid[0] == 0x02u);
	CHECK_EQ(gta4l_wifi_wmi_parse_mgmt_rx(buf, at - 1u, &mgmt),
	    GTA4L_WIFI_FORMAT);

	/* HTT builders and RX ring fill. */
	CHECK_EQ(gta4l_wifi_htt_build_version(buf, sizeof(buf)), 4u);
	CHECK_EQ(get32(buf), 0u);
	n = gta4l_wifi_htt_build_frag_bank(buf, sizeof(buf), 0xa0123000u);
	CHECK_EQ(n, 64u);
	CHECK_EQ(buf[0], 6u);
	CHECK_EQ(buf[2], 1u);
	CHECK_EQ(buf[3], 72u);
	CHECK_EQ(get32(buf + 4), 0xa0123000u);
	CHECK_EQ(get16(buf + 4 + 34), 1055u);
	CHECK_EQ(buf[4 + 32 + 16 + 8], 1u);
	CHECK_EQ(gta4l_wifi_htt_build_frag_bank(buf, 63u, 0u), 0u);

	n = gta4l_wifi_htt_build_rx_ring(buf, sizeof(buf), 0xa0001000u,
	    0xa0002000u);
	CHECK_EQ(n, 48u);
	CHECK_EQ(buf[0], 2u);
	CHECK_EQ(buf[1], 1u);
	CHECK_EQ(get32(buf + 4), 0xa0001000u);
	CHECK_EQ(get32(buf + 12), 0xa0002000u);
	CHECK_EQ(get16(buf + 20), 2048u);
	CHECK_EQ(get16(buf + 22), 2048u);
	CHECK_EQ(get16(buf + 24), 0xffffu);
	CHECK_EQ(get16(buf + 26), 1023u);
	CHECK_EQ(get16(buf + 28), 74u);
	CHECK_EQ(get16(buf + 46), 2u);
	CHECK_EQ(gta4l_wifi_htt_build_rx_ring(buf, 47u, 0u, 0u), 0u);
	n = gta4l_wifi_htt_build_aggr(buf, sizeof(buf));
	CHECK_EQ(n, 4u);
	CHECK_EQ(buf[0], 5u);
	CHECK_EQ(buf[1], 64u);
	CHECK_EQ(buf[2], 3u);
	CHECK_EQ(gta4l_wifi_htt_build_aggr(buf, 3u), 0u);

	CHECK_EQ(gta4l_wifi_htt_rx_ring_fill(ring, index, 16u, 8u,
	    0xa1000000u, 2048u), GTA4L_WIFI_OK);
	CHECK_EQ(get32(index), 8u);
	CHECK_EQ(get32(ring + 0), 0xa1000000u);
	CHECK_EQ(get32(ring + 4), 0u);
	CHECK_EQ(get32(ring + 7 * 8), 0xa1000000u + 7u * 2048u);
	CHECK_EQ(get32(ring + 8 * 8), 0u);
	CHECK_EQ(gta4l_wifi_htt_rx_ring_fill(ring, index, 16u, 17u,
	    0xa1000000u, 2048u), GTA4L_WIFI_FORMAT);
	CHECK_EQ(gta4l_wifi_htt_rx_ring_fill(ring, index, 16u, 8u,
	    0xfffff000u, 2048u), GTA4L_WIFI_FORMAT);
	buf[0] = 0u; buf[1] = 3u; buf[2] = 1u;
	CHECK_EQ(gta4l_wifi_htt_parse_version(buf, 3u, &major, &minor),
	    GTA4L_WIFI_OK);
	CHECK_EQ(major, 1u);
	CHECK_EQ(minor, 3u);
	CHECK_EQ(gta4l_wifi_htt_parse_version(buf, 2u, &major, &minor),
	    GTA4L_WIFI_FORMAT);
	buf[0] = 1u;
	CHECK_EQ(gta4l_wifi_htt_parse_version(buf, 3u, &major, &minor),
	    GTA4L_WIFI_UNSUPPORTED);
	(void)i;
}

static void
print_pin_manifest(void)
{
	size_t i;
	size_t j;

	for (i = 0; i < gta4l_wifi_firmware_pin_count; i++) {
		printf("%s %u ", gta4l_wifi_firmware_pins[i].name,
		    gta4l_wifi_firmware_pins[i].bytes);
		for (j = 0; j < 32u; j++) {
			printf("%02x", gta4l_wifi_firmware_pins[i].sha256[j]);
		}
		printf("\n");
	}
}

static void
print_modem_pin_manifest(void)
{
	size_t i;
	size_t j;

	for (i = 0; i < gta4l_wifi_modem_pin_count; i++) {
		printf("%s %u ", gta4l_wifi_modem_pins[i].name,
		    gta4l_wifi_modem_pins[i].bytes);
		for (j = 0; j < 32u; j++) {
			printf("%02x", gta4l_wifi_modem_pins[i].sha256[j]);
		}
		printf("\n");
	}
}

int
main(int argc, char **argv)
{
	if (argc > 1 && strcmp(argv[1], "--pin-hex") == 0) {
		print_pin_manifest();
		return 0;
	}
	if (argc > 1 && strcmp(argv[1], "--modem-pin-hex") == 0) {
		print_modem_pin_manifest();
		return 0;
	}
	test_smem();
	test_rpm();
	test_glink_qrtr();
	test_qmi_wlfw();
	test_wlfw_state();
	test_smmu();
	test_scm_pas();
	test_glink_descriptor();
	test_smmu_scan();
	test_sha_and_pins();
	test_gpt_fat16();
	test_fat32();
	test_mdt();
	test_rpm_glink();
	test_smem_alloc_smp2p();
	test_pas_and_modem_pins();
	test_glink_native();
	test_rmtfs();
	test_scm_assign_and_wlfw_additions();
	test_glink_wrap_and_intent_req();
	test_glink_regressions();
	test_w4_smmu_htc_wmi();
	test_fuzz();
	printf("PASS gta4l wifi core (%u checks)\n", checks);
	return 0;
}
