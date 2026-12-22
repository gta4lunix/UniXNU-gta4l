/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Portable gta4l WCN3990 control-plane core.
 *
 * Wire layouts are verified from the pinned SM6115 source references in
 * docs/wifi-w0-audit.md. This file has no kernel headers, no allocation and
 * no hardware access.
 */
#include "Gta4lWifiCore.h"

#include <string.h>

#define WIFI_U32_MAX 0xffffffffu
#define WIFI_ALIGN4(value) (((value) + 3u) & ~3u)

static uint16_t
wifi_get16(const uint8_t *p)
{
	return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t
wifi_get32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void
wifi_put16(uint8_t *p, uint16_t value)
{
	p[0] = (uint8_t)value;
	p[1] = (uint8_t)(value >> 8);
}

static void
wifi_put32(uint8_t *p, uint32_t value)
{
	p[0] = (uint8_t)value;
	p[1] = (uint8_t)(value >> 8);
	p[2] = (uint8_t)(value >> 16);
	p[3] = (uint8_t)(value >> 24);
}

static void
wifi_put64(uint8_t *p, uint64_t value)
{
	wifi_put32(p, (uint32_t)value);
	wifi_put32(p + 4, (uint32_t)(value >> 32));
}

static int
wifi_span(uint32_t limit, uint32_t offset, uint32_t length)
{
	return offset <= limit && length <= limit - offset;
}

/* ---- SMEM v12 restricted parser --------------------------------------- */
static int
wifi_smem_read(const struct gta4l_wifi_smem_reader *reader, uint32_t offset,
    void *destination, uint32_t length)
{
	if (reader == NULL || reader->read == NULL || destination == NULL ||
	    !wifi_span(reader->bytes, offset, length)) {
		return GTA4L_WIFI_BOUNDS;
	}
	return reader->read(reader->context, offset, destination, length) ?
	    GTA4L_WIFI_IO : GTA4L_WIFI_OK;
}

int
gta4l_wifi_smem_parse_layout(const struct gta4l_wifi_smem_reader *reader,
    struct gta4l_wifi_smem_layout *layout)
{
	uint8_t toc_header[32];
	uint8_t entry[48];
	uint8_t part[20];
	uint32_t toc;
	uint32_t count;
	uint32_t i;
	int status;

	if (reader == NULL || layout == NULL || reader->bytes < 4096u) {
		return GTA4L_WIFI_BOUNDS;
	}
	memset(layout, 0, sizeof(*layout));
	toc = reader->bytes - GTA4L_WIFI_SMEM_TOC_SIZE;
	status = wifi_smem_read(reader, toc, toc_header, sizeof(toc_header));
	if (status != GTA4L_WIFI_OK) {
		return status;
	}
	if (wifi_get32(toc_header) != 0x434f5424u ||
	    wifi_get32(toc_header + 4) != 1u) {
		return GTA4L_WIFI_UNSUPPORTED;
	}
	count = wifi_get32(toc_header + 8);
	if (count > (GTA4L_WIFI_SMEM_TOC_SIZE - 32u) / 48u) {
		return GTA4L_WIFI_FORMAT;
	}
	layout->count = count;
	for (i = 0; i < count; i++) {
		uint16_t host0;
		uint16_t host1;
		uint32_t offset;
		uint32_t bytes;
		uint32_t cacheline;
		int global;
		int modem;
		struct gta4l_wifi_smem_partition partition;

		status = wifi_smem_read(reader, toc + 32u + i * 48u, entry,
		    sizeof(entry));
		if (status != GTA4L_WIFI_OK) {
			return status;
		}
		host0 = wifi_get16(entry + 12);
		host1 = wifi_get16(entry + 14);
		global = host0 == GTA4L_WIFI_SMEM_HOST_GLOBAL &&
		    host1 == GTA4L_WIFI_SMEM_HOST_GLOBAL;
		modem = (host0 == GTA4L_WIFI_SMEM_HOST_APPS &&
		    host1 == GTA4L_WIFI_SMEM_HOST_MODEM) ||
		    (host1 == GTA4L_WIFI_SMEM_HOST_APPS &&
		    host0 == GTA4L_WIFI_SMEM_HOST_MODEM);
		if (!global && !modem) {
			continue;
		}
		offset = wifi_get32(entry);
		bytes = wifi_get32(entry + 4);
		cacheline = wifi_get32(entry + 16);
		if (offset == 0u && bytes == 0u) {
			continue;
		}
		if (offset == 0u || bytes < 32u || (offset & 3u) != 0u ||
		    (bytes & 3u) != 0u || !wifi_span(toc, offset, bytes) ||
		    cacheline < 4u || cacheline > 4096u ||
		    (cacheline & (cacheline - 1u)) != 0u) {
			return GTA4L_WIFI_FORMAT;
		}
		status = wifi_smem_read(reader, offset, part, sizeof(part));
		if (status != GTA4L_WIFI_OK) {
			return status;
		}
		if (wifi_get32(part) != 0x54525024u ||
		    wifi_get16(part + 4) != host0 ||
		    wifi_get16(part + 6) != host1 ||
		    wifi_get32(part + 8) != bytes) {
			return GTA4L_WIFI_FORMAT;
		}
		memset(&partition, 0, sizeof(partition));
		partition.offset = offset;
		partition.bytes = bytes;
		partition.uncached = wifi_get32(part + 12);
		partition.cached = wifi_get32(part + 16);
		partition.cacheline = cacheline;
		partition.host0 = host0;
		partition.host1 = host1;
		if (partition.uncached < 32u ||
		    partition.uncached > partition.cached ||
		    partition.cached > partition.bytes) {
			return GTA4L_WIFI_FORMAT;
		}
		if (global) {
			if (layout->has_global) {
				return GTA4L_WIFI_FORMAT;
			}
			layout->global = partition;
			layout->has_global = 1u;
		} else {
			if (layout->has_modem) {
				return GTA4L_WIFI_FORMAT;
			}
			layout->modem = partition;
			layout->has_modem = 1u;
		}
	}
	if (layout->has_global && layout->has_modem) {
		uint32_t global_end = layout->global.offset + layout->global.bytes;
		uint32_t modem_end = layout->modem.offset + layout->modem.bytes;

		if (layout->global.offset < modem_end &&
		    layout->modem.offset < global_end) {
			return GTA4L_WIFI_FORMAT;
		}
	}
	return GTA4L_WIFI_OK;
}

static int
wifi_smem_select_partition(const struct gta4l_wifi_smem_layout *layout,
    uint16_t host0, uint16_t host1,
    const struct gta4l_wifi_smem_partition **partition)
{
	int global = host0 == GTA4L_WIFI_SMEM_HOST_GLOBAL &&
	    host1 == GTA4L_WIFI_SMEM_HOST_GLOBAL;
	int modem = (host0 == GTA4L_WIFI_SMEM_HOST_APPS &&
	    host1 == GTA4L_WIFI_SMEM_HOST_MODEM) ||
	    (host1 == GTA4L_WIFI_SMEM_HOST_APPS &&
	    host0 == GTA4L_WIFI_SMEM_HOST_MODEM);

	if (global) {
		if (!layout->has_global) {
			return GTA4L_WIFI_ABSENT;
		}
		*partition = &layout->global;
		return GTA4L_WIFI_OK;
	}
	if (modem) {
		if (!layout->has_modem) {
			return GTA4L_WIFI_ABSENT;
		}
		*partition = &layout->modem;
		return GTA4L_WIFI_OK;
	}
	return GTA4L_WIFI_UNSUPPORTED;
}

int
gta4l_wifi_smem_find_item(const struct gta4l_wifi_smem_reader *reader,
    const struct gta4l_wifi_smem_layout *layout, uint16_t host0,
    uint16_t host1, uint16_t item, struct gta4l_wifi_smem_item *found)
{
	const struct gta4l_wifi_smem_partition *partition;
	uint8_t header[16];
	uint32_t cacheline;
	uint32_t stride;
	uint32_t offset;
	int status;

	if (reader == NULL || layout == NULL || found == NULL) {
		return GTA4L_WIFI_FORMAT;
	}
	memset(found, 0, sizeof(*found));
	status = wifi_smem_select_partition(layout, host0, host1, &partition);
	if (status != GTA4L_WIFI_OK) {
		return status;
	}
	if (partition->cacheline < 4u || partition->cacheline > 4096u ||
	    (partition->cacheline & (partition->cacheline - 1u)) != 0u ||
	    partition->uncached < 32u ||
	    partition->uncached > partition->cached ||
	    partition->cached > partition->bytes ||
	    !wifi_span(reader->bytes, partition->offset, partition->bytes)) {
		return GTA4L_WIFI_FORMAT;
	}
	/* Ascending private entries live before the uncached boundary. */
	for (offset = 32u; offset < partition->uncached;) {
		uint32_t bytes;
		uint16_t pad;
		uint16_t gap;

		if (!wifi_span(partition->uncached, offset, sizeof(header))) {
			return GTA4L_WIFI_FORMAT;
		}
		status = wifi_smem_read(reader, partition->offset + offset,
		    header, sizeof(header));
		if (status != GTA4L_WIFI_OK) {
			return status;
		}
		bytes = wifi_get32(header + 4);
		pad = wifi_get16(header + 8);
		gap = wifi_get16(header + 10);
		if (wifi_get16(header) != 0xa5a5u || pad > bytes ||
		    bytes > WIFI_U32_MAX - offset ||
		    !wifi_span(partition->uncached, offset + 16u, gap) ||
		    !wifi_span(partition->uncached, offset + 16u + gap, bytes)) {
			return GTA4L_WIFI_FORMAT;
		}
		if (wifi_get16(header + 2) == item) {
			found->offset = partition->offset + offset + 16u + gap;
			found->bytes = bytes - pad;
			return GTA4L_WIFI_OK;
		}
		offset += 16u + gap + bytes;
	}
	/* Cached entries are packed downward from the end of the partition. */
	cacheline = partition->cacheline;
	stride = (16u + cacheline - 1u) & ~(cacheline - 1u);
	if (stride == 0u || stride > partition->bytes) {
		return GTA4L_WIFI_FORMAT;
	}
	if (partition->bytes >= stride) {
		offset = partition->bytes - stride;
		while (offset > partition->cached) {
			uint32_t bytes;
			uint16_t pad;

			if (!wifi_span(partition->bytes, offset, stride)) {
				return GTA4L_WIFI_FORMAT;
			}
			status = wifi_smem_read(reader,
			    partition->offset + offset, header,
			    sizeof(header));
			if (status != GTA4L_WIFI_OK) {
				return status;
			}
			bytes = wifi_get32(header + 4);
			pad = wifi_get16(header + 8);
			if (wifi_get16(header) != 0xa5a5u || pad > bytes ||
			    bytes > offset || offset - bytes < partition->cached) {
				return GTA4L_WIFI_FORMAT;
			}
			if (wifi_get16(header + 2) == item) {
				found->offset = partition->offset + offset - bytes;
				found->bytes = bytes - pad;
				return GTA4L_WIFI_OK;
			}
			if (bytes + stride > offset) {
				break;
			}
			offset -= bytes + stride;
		}
	}
	return GTA4L_WIFI_ABSENT;
}

int
gta4l_wifi_smp2p_parse_inbound(const struct gta4l_wifi_smem_reader *reader,
    const struct gta4l_wifi_smem_item *item,
    struct gta4l_wifi_smp2p_state *state)
{
	uint8_t header[20];
	uint8_t entry[20];
	static const char slave_name[] = "slave-kernel";
	uint16_t total;
	uint16_t valid;
	uint16_t i;
	int status;

	if (reader == NULL || item == NULL || state == NULL ||
	    item->bytes < sizeof(header)) {
		return GTA4L_WIFI_FORMAT;
	}
	memset(state, 0, sizeof(*state));
	status = wifi_smem_read(reader, item->offset, header, sizeof(header));
	if (status != GTA4L_WIFI_OK) {
		return status;
	}
	if (wifi_get32(header) != 0x504d5324u || header[4] < 1u ||
	    header[4] > 2u ||
	    wifi_get16(header + 8) != GTA4L_WIFI_SMEM_HOST_MODEM ||
	    wifi_get16(header + 10) != GTA4L_WIFI_SMEM_HOST_APPS) {
		return GTA4L_WIFI_FORMAT;
	}
	total = wifi_get16(header + 12);
	valid = wifi_get16(header + 14);
	if (total > 16u || valid > total ||
	    item->bytes < 20u + 20u * (uint32_t)valid) {
		return GTA4L_WIFI_FORMAT;
	}
	state->version = header[4];
	state->features = wifi_get32(header + 4) >> 8;
	state->valid = valid;
	state->flags = wifi_get32(header + 16);
	for (i = 0; i < valid; i++) {
		size_t j;

		status = wifi_smem_read(reader,
		    item->offset + 20u + 20u * (uint32_t)i, entry,
		    sizeof(entry));
		if (status != GTA4L_WIFI_OK) {
			return status;
		}
		for (j = 0; j < sizeof(slave_name); j++) {
			if (entry[j] != (uint8_t)slave_name[j]) {
				break;
			}
		}
		if (j == sizeof(slave_name)) {
			state->has_slave = 1u;
			state->state = wifi_get32(entry + 16);
		}
	}
	return GTA4L_WIFI_OK;
}

/* ---- RPM-GLINK request serialization ---------------------------------- */
size_t
gta4l_wifi_rpm_build(uint8_t *out, size_t capacity, uint32_t msg_id,
    uint32_t state_flags, uint32_t resource_type, uint32_t resource_id,
    const struct gta4l_wifi_rpm_value *values, size_t count)
{
	size_t payload;
	size_t total;
	size_t i;

	if (out == NULL || values == NULL || count == 0u ||
	    count > GTA4L_WIFI_RPM_MAX_VALUES) {
		return 0u;
	}
	payload = count * 12u;
	total = 8u + 20u + payload;
	if (total >= GTA4L_WIFI_RPM_MAX_PACKET || total > capacity) {
		return 0u;
	}
	wifi_put32(out + 0, GTA4L_WIFI_RPM_SERVICE_REQUEST);
	wifi_put32(out + 4, (uint32_t)(20u + payload));
	wifi_put32(out + 8, msg_id);
	wifi_put32(out + 12, state_flags);
	wifi_put32(out + 16, resource_type);
	wifi_put32(out + 20, resource_id);
	wifi_put32(out + 24, (uint32_t)payload);
	for (i = 0; i < count; i++) {
		uint8_t *entry = out + 28u + i * 12u;

		wifi_put32(entry + 0, values[i].key);
		wifi_put32(entry + 4, 4u);
		wifi_put32(entry + 8, values[i].value);
	}
	return total;
}

/* ---- GLINK / QRTR / QMI framing --------------------------------------- */
size_t
gta4l_wifi_glink_build(uint8_t *out, size_t capacity,
    const struct gta4l_wifi_glink_header *header)
{
	if (out == NULL || header == NULL ||
	    capacity < GTA4L_WIFI_GLINK_HEADER_SIZE) {
		return 0u;
	}
	wifi_put16(out + 0, header->cmd);
	wifi_put16(out + 2, header->param1);
	wifi_put32(out + 4, header->param2);
	return GTA4L_WIFI_GLINK_HEADER_SIZE;
}

int
gta4l_wifi_glink_parse(const uint8_t *data, size_t length,
    struct gta4l_wifi_glink_header *header, const uint8_t **payload,
    size_t *payload_length)
{
	if (data == NULL || header == NULL || payload == NULL ||
	    payload_length == NULL || length < GTA4L_WIFI_GLINK_HEADER_SIZE) {
		return GTA4L_WIFI_FORMAT;
	}
	header->cmd = wifi_get16(data + 0);
	header->param1 = wifi_get16(data + 2);
	header->param2 = wifi_get32(data + 4);
	*payload = data + GTA4L_WIFI_GLINK_HEADER_SIZE;
	*payload_length = length - GTA4L_WIFI_GLINK_HEADER_SIZE;
	return GTA4L_WIFI_OK;
}

size_t
gta4l_wifi_qrtr_build(uint8_t *out, size_t capacity,
    const struct gta4l_wifi_qrtr_header *header, const uint8_t *payload,
    size_t payload_length)
{
	size_t padded;
	size_t total;

	if (out == NULL || header == NULL ||
	    (payload == NULL && payload_length != 0u) ||
	    payload_length > WIFI_U32_MAX ||
	    header->size != payload_length) {
		return 0u;
	}
	if (payload_length > SIZE_MAX - 3u) {
		return 0u;
	}
	padded = WIFI_ALIGN4(payload_length);
	if (padded > SIZE_MAX - GTA4L_WIFI_QRTR_HEADER_SIZE) {
		return 0u;
	}
	total = GTA4L_WIFI_QRTR_HEADER_SIZE + padded;
	if (total > capacity) {
		return 0u;
	}
	wifi_put32(out + 0, GTA4L_WIFI_QRTR_VERSION);
	wifi_put32(out + 4, header->type);
	wifi_put32(out + 8, header->src_node);
	wifi_put32(out + 12, header->src_port);
	wifi_put32(out + 16, header->confirm_rx);
	wifi_put32(out + 20, header->size);
	wifi_put32(out + 24, header->dst_node);
	wifi_put32(out + 28, header->dst_port);
	if (payload_length != 0u) {
		memcpy(out + GTA4L_WIFI_QRTR_HEADER_SIZE, payload,
		    payload_length);
	}
	if (padded != payload_length) {
		memset(out + GTA4L_WIFI_QRTR_HEADER_SIZE + payload_length, 0,
		    padded - payload_length);
	}
	return total;
}

int
gta4l_wifi_qrtr_parse(const uint8_t *data, size_t length,
    struct gta4l_wifi_qrtr_header *header, const uint8_t **payload,
    size_t *payload_length)
{
	uint32_t size;
	size_t padded;

	if (data == NULL || header == NULL || payload == NULL ||
	    payload_length == NULL ||
	    length < GTA4L_WIFI_QRTR_HEADER_SIZE) {
		return GTA4L_WIFI_FORMAT;
	}
	if (wifi_get32(data + 0) != GTA4L_WIFI_QRTR_VERSION) {
		return GTA4L_WIFI_FORMAT;
	}
	size = wifi_get32(data + 20);
	if (size > WIFI_U32_MAX - 3u) {
		return GTA4L_WIFI_FORMAT;
	}
	padded = WIFI_ALIGN4((size_t)size);
	if (padded > SIZE_MAX - GTA4L_WIFI_QRTR_HEADER_SIZE ||
	    length != GTA4L_WIFI_QRTR_HEADER_SIZE + padded) {
		return GTA4L_WIFI_FORMAT;
	}
	header->type = wifi_get32(data + 4);
	if (header->type < GTA4L_WIFI_QRTR_TYPE_DATA ||
	    header->type > GTA4L_WIFI_QRTR_TYPE_DEL_LOOKUP) {
		return GTA4L_WIFI_FORMAT;
	}
	header->src_node = wifi_get32(data + 8);
	header->src_port = wifi_get32(data + 12);
	header->confirm_rx = wifi_get32(data + 16);
	header->size = size;
	header->dst_node = wifi_get32(data + 24);
	header->dst_port = wifi_get32(data + 28);
	*payload = data + GTA4L_WIFI_QRTR_HEADER_SIZE;
	*payload_length = (size_t)size;
	return GTA4L_WIFI_OK;
}

int
gta4l_wifi_qrtr_parse_server(const uint8_t *data, size_t length,
    uint32_t *service, uint32_t *version, uint32_t *instance, uint32_t *node,
    uint32_t *port, int *up)
{
	struct gta4l_wifi_qrtr_header header;
	const uint8_t *payload = NULL;
	size_t payload_length = 0;
	int status;

	if (service == NULL || version == NULL || instance == NULL ||
	    node == NULL || port == NULL || up == NULL) {
		return GTA4L_WIFI_FORMAT;
	}
	status = gta4l_wifi_qrtr_parse(data, length, &header, &payload,
	    &payload_length);
	if (status != GTA4L_WIFI_OK) {
		return status;
	}
	if ((header.type != GTA4L_WIFI_QRTR_TYPE_NEW_SERVER &&
	    header.type != GTA4L_WIFI_QRTR_TYPE_DEL_SERVER) ||
	    payload_length != GTA4L_WIFI_QRTR_CTRL_SIZE ||
	    wifi_get32(payload) != header.type) {
		return GTA4L_WIFI_FORMAT;
	}
	*service = wifi_get32(payload + 4);
	*version = wifi_get32(payload + 8) & 0xffu;
	*instance = wifi_get32(payload + 8) >> 8;
	*node = wifi_get32(payload + 12);
	*port = wifi_get32(payload + 16);
	*up = header.type == GTA4L_WIFI_QRTR_TYPE_NEW_SERVER;
	return GTA4L_WIFI_OK;
}

void
gta4l_wifi_qmi_begin(struct gta4l_wifi_qmi_builder *builder, uint8_t *data,
    size_t capacity, uint8_t type, uint16_t transaction,
    uint16_t message_id)
{
	if (builder == NULL) {
		return;
	}
	builder->data = data;
	builder->capacity = capacity;
	builder->used = 0u;
	builder->error = 1;
	if (data == NULL || capacity < GTA4L_WIFI_QMI_HEADER_SIZE) {
		return;
	}
	data[0] = type;
	wifi_put16(data + 1, transaction);
	wifi_put16(data + 3, message_id);
	wifi_put16(data + 5, 0u);
	builder->used = GTA4L_WIFI_QMI_HEADER_SIZE;
	builder->error = 0;
}

void
gta4l_wifi_qmi_add_tlv(struct gta4l_wifi_qmi_builder *builder, uint8_t tag,
    const uint8_t *data, uint16_t length)
{
	size_t tlv_bytes;

	if (builder == NULL || builder->error != 0) {
		return;
	}
	if ((length != 0u && data == NULL) ||
	    builder->used > builder->capacity) {
		builder->error = 1;
		return;
	}
	tlv_bytes = 3u + (size_t)length;
	if (tlv_bytes > builder->capacity - builder->used ||
	    builder->used - GTA4L_WIFI_QMI_HEADER_SIZE + tlv_bytes >
	    UINT16_MAX) {
		builder->error = 1;
		return;
	}
	builder->data[builder->used] = tag;
	wifi_put16(builder->data + builder->used + 1, length);
	if (length != 0u) {
		memcpy(builder->data + builder->used + 3u, data, length);
	}
	builder->used += tlv_bytes;
}

void
gta4l_wifi_qmi_add_u8(struct gta4l_wifi_qmi_builder *builder, uint8_t tag,
    uint8_t value)
{
	gta4l_wifi_qmi_add_tlv(builder, tag, &value, 1u);
}

void
gta4l_wifi_qmi_add_u16(struct gta4l_wifi_qmi_builder *builder, uint8_t tag,
    uint16_t value)
{
	uint8_t bytes[2];

	wifi_put16(bytes, value);
	gta4l_wifi_qmi_add_tlv(builder, tag, bytes, sizeof(bytes));
}

void
gta4l_wifi_qmi_add_u32(struct gta4l_wifi_qmi_builder *builder, uint8_t tag,
    uint32_t value)
{
	uint8_t bytes[4];

	wifi_put32(bytes, value);
	gta4l_wifi_qmi_add_tlv(builder, tag, bytes, sizeof(bytes));
}

void
gta4l_wifi_qmi_add_u64(struct gta4l_wifi_qmi_builder *builder, uint8_t tag,
    uint64_t value)
{
	uint8_t bytes[8];

	wifi_put64(bytes, value);
	gta4l_wifi_qmi_add_tlv(builder, tag, bytes, sizeof(bytes));
}

size_t
gta4l_wifi_qmi_finish(struct gta4l_wifi_qmi_builder *builder)
{
	size_t payload;

	if (builder == NULL || builder->error != 0 ||
	    builder->used < GTA4L_WIFI_QMI_HEADER_SIZE ||
	    builder->used - GTA4L_WIFI_QMI_HEADER_SIZE > UINT16_MAX) {
		return 0u;
	}
	payload = builder->used - GTA4L_WIFI_QMI_HEADER_SIZE;
	wifi_put16(builder->data + 5, (uint16_t)payload);
	return builder->used;
}

int
gta4l_wifi_qmi_parse(const uint8_t *data, size_t length,
    struct gta4l_wifi_qmi_message *message)
{
	uint32_t offset;
	uint16_t tlv_length;

	if (data == NULL || message == NULL ||
	    length < GTA4L_WIFI_QMI_HEADER_SIZE ||
	    length - GTA4L_WIFI_QMI_HEADER_SIZE > UINT16_MAX) {
		return GTA4L_WIFI_FORMAT;
	}
	if (data[0] != GTA4L_WIFI_QMI_REQUEST &&
	    data[0] != GTA4L_WIFI_QMI_RESPONSE &&
	    data[0] != GTA4L_WIFI_QMI_INDICATION) {
		return GTA4L_WIFI_FORMAT;
	}
	tlv_length = wifi_get16(data + 5);
	if (length - GTA4L_WIFI_QMI_HEADER_SIZE != tlv_length) {
		return GTA4L_WIFI_FORMAT;
	}
	for (offset = 0; offset < tlv_length;) {
		uint16_t size;

		if (!wifi_span(tlv_length, offset, 3u)) {
			return GTA4L_WIFI_FORMAT;
		}
		size = wifi_get16(data + GTA4L_WIFI_QMI_HEADER_SIZE +
		    offset + 1u);
		if (!wifi_span(tlv_length, offset + 3u, size)) {
			return GTA4L_WIFI_FORMAT;
		}
		offset += 3u + size;
	}
	message->type = data[0];
	message->transaction = wifi_get16(data + 1);
	message->message_id = wifi_get16(data + 3);
	message->length = tlv_length;
	message->tlvs = data + GTA4L_WIFI_QMI_HEADER_SIZE;
	return GTA4L_WIFI_OK;
}

int
gta4l_wifi_qmi_tlv(const struct gta4l_wifi_qmi_message *message, uint8_t tag,
    const uint8_t **data, uint16_t *length)
{
	uint32_t offset;
	int found = 0;

	if (message == NULL || data == NULL || length == NULL ||
	    (message->tlvs == NULL && message->length != 0u)) {
		return GTA4L_WIFI_FORMAT;
	}
	for (offset = 0; offset < message->length;) {
		uint16_t size;

		if (!wifi_span(message->length, offset, 3u)) {
			return GTA4L_WIFI_FORMAT;
		}
		size = wifi_get16(message->tlvs + offset + 1u);
		if (!wifi_span(message->length, offset + 3u, size)) {
			return GTA4L_WIFI_FORMAT;
		}
		if (message->tlvs[offset] == tag) {
			if (found) {
				return GTA4L_WIFI_FORMAT;
			}
			*data = message->tlvs + offset + 3u;
			*length = size;
			found = 1;
		}
		offset += 3u + size;
	}
	return found ? GTA4L_WIFI_OK : GTA4L_WIFI_ABSENT;
}

int
gta4l_wifi_qmi_response(const struct gta4l_wifi_qmi_message *message,
    uint16_t transaction, uint16_t message_id, uint16_t *remote_error)
{
	const uint8_t *data = NULL;
	uint16_t length = 0;
	uint16_t result;
	uint16_t error;
	int status;

	if (message == NULL || remote_error == NULL) {
		return GTA4L_WIFI_FORMAT;
	}
	if (message->type != GTA4L_WIFI_QMI_RESPONSE ||
	    message->transaction != transaction ||
	    message->message_id != message_id) {
		return GTA4L_WIFI_FORMAT;
	}
	status = gta4l_wifi_qmi_tlv(message, 0x02u, &data, &length);
	if (status != GTA4L_WIFI_OK || length != 4u) {
		return GTA4L_WIFI_FORMAT;
	}
	result = wifi_get16(data + 0);
	error = wifi_get16(data + 2);
	if (result > 1u || (result == 0u && error != 0u)) {
		return GTA4L_WIFI_FORMAT;
	}
	*remote_error = error;
	return result != 0u ? GTA4L_WIFI_REMOTE : GTA4L_WIFI_OK;
}

/* ---- WLFW request builders and parsers -------------------------------- */
size_t
gta4l_wifi_wlfw_ind_register(uint8_t *out, size_t capacity,
    uint16_t transaction, uint32_t client_id, int fw_ready_enable,
    int msa_ready_enable, int pin_connect_enable)
{
	struct gta4l_wifi_qmi_builder builder;
	size_t length;

	gta4l_wifi_qmi_begin(&builder, out, capacity,
	    GTA4L_WIFI_QMI_REQUEST, transaction,
	    GTA4L_WIFI_WLFW_IND_REGISTER_REQ);
	if (fw_ready_enable) {
		gta4l_wifi_qmi_add_u8(&builder, 0x10u, 1u);
	}
	if (msa_ready_enable) {
		gta4l_wifi_qmi_add_u8(&builder, 0x13u, 1u);
	}
	if (pin_connect_enable) {
		gta4l_wifi_qmi_add_u8(&builder, 0x14u, 1u);
	}
	gta4l_wifi_qmi_add_u32(&builder, 0x15u, client_id);
	length = gta4l_wifi_qmi_finish(&builder);
	return length;
}

size_t
gta4l_wifi_wlfw_host_cap(uint8_t *out, size_t capacity,
    uint16_t transaction, uint32_t daemon_support)
{
	struct gta4l_wifi_qmi_builder builder;
	size_t length;

	gta4l_wifi_qmi_begin(&builder, out, capacity,
	    GTA4L_WIFI_QMI_REQUEST, transaction,
	    GTA4L_WIFI_WLFW_HOST_CAP_REQ);
	gta4l_wifi_qmi_add_u32(&builder, 0x10u, daemon_support);
	length = gta4l_wifi_qmi_finish(&builder);
	return length;
}

size_t
gta4l_wifi_wlfw_msa_info(uint8_t *out, size_t capacity,
    uint16_t transaction, uint64_t base, uint32_t size)
{
	struct gta4l_wifi_qmi_builder builder;
	size_t length;

	if (base != GTA4L_WIFI_MSA_BASE || size != GTA4L_WIFI_MSA_SIZE) {
		return 0u;
	}
	gta4l_wifi_qmi_begin(&builder, out, capacity,
	    GTA4L_WIFI_QMI_REQUEST, transaction,
	    GTA4L_WIFI_WLFW_MSA_INFO_REQ);
	gta4l_wifi_qmi_add_u64(&builder, 0x01u, base);
	gta4l_wifi_qmi_add_u32(&builder, 0x02u, size);
	length = gta4l_wifi_qmi_finish(&builder);
	return length;
}

size_t
gta4l_wifi_wlfw_msa_ready(uint8_t *out, size_t capacity,
    uint16_t transaction)
{
	struct gta4l_wifi_qmi_builder builder;

	gta4l_wifi_qmi_begin(&builder, out, capacity,
	    GTA4L_WIFI_QMI_REQUEST, transaction,
	    GTA4L_WIFI_WLFW_MSA_READY_REQ);
	return gta4l_wifi_qmi_finish(&builder);
}

static uint8_t *
wifi_qmi_reserve_tlv(struct gta4l_wifi_qmi_builder *builder, uint8_t tag,
    size_t payload_length)
{
	size_t total;

	if (builder == NULL || builder->error != 0 ||
	    payload_length > UINT16_MAX ||
	    builder->used > builder->capacity) {
		if (builder != NULL) {
			builder->error = 1;
		}
		return NULL;
	}
	total = 3u + payload_length;
	if (total > builder->capacity - builder->used ||
	    builder->used - GTA4L_WIFI_QMI_HEADER_SIZE + total >
	    UINT16_MAX) {
		builder->error = 1;
		return NULL;
	}
	builder->data[builder->used] = tag;
	wifi_put16(builder->data + builder->used + 1,
	    (uint16_t)payload_length);
	builder->used += total;
	return builder->data + builder->used - payload_length;
}

size_t
gta4l_wifi_wlfw_bdf_download(uint8_t *out, size_t capacity,
    uint16_t transaction, uint32_t total_size, uint32_t segment_id,
    const uint8_t *data, uint32_t length, int end)
{
	struct gta4l_wifi_qmi_builder builder;
	uint8_t *payload;
	uint8_t header[2];
	size_t result;

	if (length > GTA4L_WIFI_WLFW_MAX_DATA ||
	    (length != 0u && data == NULL) ||
	    total_size < length) {
		return 0u;
	}
	gta4l_wifi_qmi_begin(&builder, out, capacity,
	    GTA4L_WIFI_QMI_REQUEST, transaction,
	    GTA4L_WIFI_WLFW_BDF_DOWNLOAD_REQ);
	gta4l_wifi_qmi_add_u8(&builder, 0x01u, 1u); /* valid */
	gta4l_wifi_qmi_add_u32(&builder, 0x10u, 0u); /* file_id = 0 */
	gta4l_wifi_qmi_add_u32(&builder, 0x11u, total_size);
	gta4l_wifi_qmi_add_u32(&builder, 0x12u, segment_id);
	payload = wifi_qmi_reserve_tlv(&builder, 0x13u, 2u + (size_t)length);
	if (payload != NULL) {
		wifi_put16(header, (uint16_t)length);
		memcpy(payload, header, sizeof(header));
		if (length != 0u) {
			memcpy(payload + sizeof(header), data, length);
		}
	}
	gta4l_wifi_qmi_add_u8(&builder, 0x14u, end ? 1u : 0u);
	result = gta4l_wifi_qmi_finish(&builder);
	return result;
}

size_t
gta4l_wifi_wlfw_wlan_mode(uint8_t *out, size_t capacity,
    uint16_t transaction, uint32_t mode, int have_hw_debug,
    uint8_t hw_debug)
{
	struct gta4l_wifi_qmi_builder builder;
	size_t length;

	gta4l_wifi_qmi_begin(&builder, out, capacity,
	    GTA4L_WIFI_QMI_REQUEST, transaction,
	    GTA4L_WIFI_WLFW_WLAN_MODE_REQ);
	gta4l_wifi_qmi_add_u32(&builder, 0x01u, mode);
	if (have_hw_debug) {
		gta4l_wifi_qmi_add_u8(&builder, 0x10u, hw_debug);
	}
	length = gta4l_wifi_qmi_finish(&builder);
	return length;
}

static uint8_t *
wifi_qmi_array_tlv(struct gta4l_wifi_qmi_builder *builder, uint8_t tag,
    size_t count, size_t element_size)
{
	uint8_t *payload;
	size_t payload_length;

	if (count == 0u || count > 0xffu ||
	    element_size > WIFI_U32_MAX / count) {
		if (builder != NULL) {
			builder->error = 1;
		}
		return NULL;
	}
	payload_length = 1u + count * element_size;
	payload = wifi_qmi_reserve_tlv(builder, tag, payload_length);
	if (payload != NULL) {
		payload[0] = (uint8_t)count;
	}
	return payload == NULL ? NULL : payload + 1u;
}

size_t
gta4l_wifi_wlfw_wlan_cfg(uint8_t *out, size_t capacity,
    uint16_t transaction, const struct gta4l_wifi_wlan_cfg *config)
{
	struct gta4l_wifi_qmi_builder builder;
	uint8_t *array;
	size_t i;
	size_t length;

	if (config == NULL ||
	    config->tgt_count > GTA4L_WIFI_WLFW_MAX_CE ||
	    config->svc_count > GTA4L_WIFI_WLFW_MAX_SVC ||
	    config->shadow_count > GTA4L_WIFI_WLFW_MAX_SHADOW ||
	    config->shadow_v2_count > GTA4L_WIFI_WLFW_MAX_SHADOW_V2 ||
	    (config->tgt_count != 0u && config->tgt == NULL) ||
	    (config->svc_count != 0u && config->svc == NULL) ||
	    (config->shadow_count != 0u && config->shadow == NULL) ||
	    (config->shadow_v2_count != 0u && config->shadow_v2 == NULL)) {
		return 0u;
	}
	gta4l_wifi_qmi_begin(&builder, out, capacity,
	    GTA4L_WIFI_QMI_REQUEST, transaction,
	    GTA4L_WIFI_WLFW_WLAN_CFG_REQ);
	if (config->tgt_count != 0u) {
		array = wifi_qmi_array_tlv(&builder, 0x11u, config->tgt_count,
		    20u);
		if (array != NULL) {
			for (i = 0; i < config->tgt_count; i++) {
				uint8_t *entry = array + i * 20u;

				wifi_put32(entry + 0, config->tgt[i].pipe_num);
				wifi_put32(entry + 4, config->tgt[i].pipe_dir);
				wifi_put32(entry + 8, config->tgt[i].nentries);
				wifi_put32(entry + 12,
				    config->tgt[i].nbytes_max);
				wifi_put32(entry + 16, config->tgt[i].flags);
			}
		}
	}
	if (config->svc_count != 0u) {
		array = wifi_qmi_array_tlv(&builder, 0x12u, config->svc_count,
		    12u);
		if (array != NULL) {
			for (i = 0; i < config->svc_count; i++) {
				uint8_t *entry = array + i * 12u;

				wifi_put32(entry + 0,
				    config->svc[i].service_id);
				wifi_put32(entry + 4, config->svc[i].pipe_dir);
				wifi_put32(entry + 8, config->svc[i].pipe_num);
			}
		}
	}
	if (config->shadow_count != 0u) {
		array = wifi_qmi_array_tlv(&builder, 0x13u,
		    config->shadow_count, 4u);
		if (array != NULL) {
			for (i = 0; i < config->shadow_count; i++) {
				uint8_t *entry = array + i * 4u;

				wifi_put16(entry + 0, config->shadow[i].id);
				wifi_put16(entry + 2, config->shadow[i].offset);
			}
		}
	}
	if (config->shadow_v2_count != 0u) {
		array = wifi_qmi_array_tlv(&builder, 0x14u,
		    config->shadow_v2_count, 4u);
		if (array != NULL) {
			for (i = 0; i < config->shadow_v2_count; i++) {
				wifi_put32(array + i * 4u,
				    config->shadow_v2[i]);
			}
		}
	}
	length = gta4l_wifi_qmi_finish(&builder);
	return length;
}

int
gta4l_wifi_wlfw_parse_cap(const struct gta4l_wifi_qmi_message *message,
    struct gta4l_wifi_capability *capability)
{
	const uint8_t *data = NULL;
	uint16_t length = 0;
	uint16_t remote_error = 0;
	int status;

	if (message == NULL || capability == NULL) {
		return GTA4L_WIFI_FORMAT;
	}
	memset(capability, 0, sizeof(*capability));
	status = gta4l_wifi_qmi_response(message, message->transaction,
	    GTA4L_WIFI_WLFW_CAP_REQ, &remote_error);
	if (status != GTA4L_WIFI_OK) {
		return status;
	}
	status = gta4l_wifi_qmi_tlv(message, 0x10u, &data, &length);
	if (status == GTA4L_WIFI_OK) {
		if (length != 8u) {
			return GTA4L_WIFI_FORMAT;
		}
		capability->chip_info_valid = 1u;
		capability->chip_id = wifi_get32(data + 0);
		capability->chip_family = wifi_get32(data + 4);
	} else if (status != GTA4L_WIFI_ABSENT) {
		return status;
	}
	status = gta4l_wifi_qmi_tlv(message, 0x11u, &data, &length);
	if (status == GTA4L_WIFI_OK) {
		if (length != 4u) {
			return GTA4L_WIFI_FORMAT;
		}
		capability->board_info_valid = 1u;
		capability->board_id = wifi_get32(data);
	} else if (status != GTA4L_WIFI_ABSENT) {
		return status;
	}
	status = gta4l_wifi_qmi_tlv(message, 0x12u, &data, &length);
	if (status == GTA4L_WIFI_OK) {
		if (length != 4u) {
			return GTA4L_WIFI_FORMAT;
		}
		capability->soc_info_valid = 1u;
		capability->soc_id = wifi_get32(data);
	} else if (status != GTA4L_WIFI_ABSENT) {
		return status;
	}
	status = gta4l_wifi_qmi_tlv(message, 0x13u, &data, &length);
	if (status == GTA4L_WIFI_OK) {
		uint8_t string_length;

		if (length < 5u) {
			return GTA4L_WIFI_FORMAT;
		}
		string_length = data[4];
		if (length != 5u + string_length ||
		    string_length >= sizeof(capability->fw_build_timestamp)) {
			return GTA4L_WIFI_FORMAT;
		}
		capability->fw_version_valid = 1u;
		capability->fw_version = wifi_get32(data + 0);
		memcpy(capability->fw_build_timestamp, data + 5,
		    string_length);
		capability->fw_build_timestamp[string_length] = '\0';
	} else if (status != GTA4L_WIFI_ABSENT) {
		return status;
	}
	status = gta4l_wifi_qmi_tlv(message, 0x14u, &data, &length);
	if (status == GTA4L_WIFI_OK) {
		if (length >= sizeof(capability->fw_build_id)) {
			return GTA4L_WIFI_FORMAT;
		}
		capability->fw_build_id_valid = 1u;
		memcpy(capability->fw_build_id, data, length);
		capability->fw_build_id[length] = '\0';
	} else if (status != GTA4L_WIFI_ABSENT) {
		return status;
	}
	status = gta4l_wifi_qmi_tlv(message, 0x15u, &data, &length);
	if (status == GTA4L_WIFI_OK) {
		if (length != 1u) {
			return GTA4L_WIFI_FORMAT;
		}
		capability->num_macs_valid = 1u;
		capability->num_macs = data[0];
	} else if (status != GTA4L_WIFI_ABSENT) {
		return status;
	}
	return GTA4L_WIFI_OK;
}

void
gta4l_wifi_wlfw_state_init(struct gta4l_wifi_wlfw_state *state)
{
	if (state == NULL) {
		return;
	}
	state->phase = GTA4L_WIFI_WLFW_PHASE_IDLE;
	state->failed = 0u;
}

uint16_t
gta4l_wifi_wlfw_next_request(const struct gta4l_wifi_wlfw_state *state)
{
	if (state == NULL || state->failed != 0u) {
		return 0u;
	}
	switch (state->phase) {
	case GTA4L_WIFI_WLFW_PHASE_REGISTER:
		return GTA4L_WIFI_WLFW_IND_REGISTER_REQ;
	case GTA4L_WIFI_WLFW_PHASE_HOST_CAP:
		return GTA4L_WIFI_WLFW_HOST_CAP_REQ;
	case GTA4L_WIFI_WLFW_PHASE_MSA_INFO:
		return GTA4L_WIFI_WLFW_MSA_INFO_REQ;
	case GTA4L_WIFI_WLFW_PHASE_MSA_READY:
		return GTA4L_WIFI_WLFW_MSA_READY_REQ;
	case GTA4L_WIFI_WLFW_PHASE_CAP:
		return GTA4L_WIFI_WLFW_CAP_REQ;
	case GTA4L_WIFI_WLFW_PHASE_BDF:
		return GTA4L_WIFI_WLFW_BDF_DOWNLOAD_REQ;
	case GTA4L_WIFI_WLFW_PHASE_CAL_REPORT:
		return GTA4L_WIFI_WLFW_CAL_REPORT_REQ;
	case GTA4L_WIFI_WLFW_PHASE_WLAN_CFG:
		return GTA4L_WIFI_WLFW_WLAN_CFG_REQ;
	case GTA4L_WIFI_WLFW_PHASE_WLAN_MODE:
		return GTA4L_WIFI_WLFW_WLAN_MODE_REQ;
	default:
		return 0u;
	}
}

static int
wifi_wlfw_advance(struct gta4l_wifi_wlfw_state *state, uint8_t expected,
    uint8_t next)
{
	if (state->phase != expected) {
		state->phase = GTA4L_WIFI_WLFW_PHASE_FAILED;
		state->failed = 1u;
		return GTA4L_WIFI_FORMAT;
	}
	state->phase = next;
	return GTA4L_WIFI_OK;
}

int
gta4l_wifi_wlfw_event(struct gta4l_wifi_wlfw_state *state,
    enum gta4l_wifi_wlfw_event event)
{
	if (state == NULL) {
		return GTA4L_WIFI_FORMAT;
	}
	if (state->failed != 0u ||
	    state->phase == GTA4L_WIFI_WLFW_PHASE_FAILED) {
		return GTA4L_WIFI_FORMAT;
	}
	if (event == GTA4L_WIFI_WLFW_EV_FAILED) {
		state->phase = GTA4L_WIFI_WLFW_PHASE_FAILED;
		state->failed = 1u;
		return GTA4L_WIFI_OK;
	}
	switch (event) {
	case GTA4L_WIFI_WLFW_EV_SERVER_ARRIVE:
		return wifi_wlfw_advance(state, GTA4L_WIFI_WLFW_PHASE_IDLE,
		    GTA4L_WIFI_WLFW_PHASE_REGISTER);
	case GTA4L_WIFI_WLFW_EV_REGISTER_DONE:
		return wifi_wlfw_advance(state,
		    GTA4L_WIFI_WLFW_PHASE_REGISTER,
		    GTA4L_WIFI_WLFW_PHASE_HOST_CAP);
	case GTA4L_WIFI_WLFW_EV_SKIP_HOST_CAP:
	case GTA4L_WIFI_WLFW_EV_HOST_CAP_DONE:
		return wifi_wlfw_advance(state,
		    GTA4L_WIFI_WLFW_PHASE_HOST_CAP,
		    GTA4L_WIFI_WLFW_PHASE_MSA_INFO);
	case GTA4L_WIFI_WLFW_EV_MSA_INFO_DONE:
		return wifi_wlfw_advance(state,
		    GTA4L_WIFI_WLFW_PHASE_MSA_INFO,
		    GTA4L_WIFI_WLFW_PHASE_MSA_READY);
	case GTA4L_WIFI_WLFW_EV_MSA_READY_DONE:
		return wifi_wlfw_advance(state,
		    GTA4L_WIFI_WLFW_PHASE_MSA_READY,
		    GTA4L_WIFI_WLFW_PHASE_CAP);
	case GTA4L_WIFI_WLFW_EV_CAP_DONE:
		return wifi_wlfw_advance(state, GTA4L_WIFI_WLFW_PHASE_CAP,
		    GTA4L_WIFI_WLFW_PHASE_WAIT_MSA_READY_IND);
	case GTA4L_WIFI_WLFW_EV_MSA_READY_IND:
		return wifi_wlfw_advance(state,
		    GTA4L_WIFI_WLFW_PHASE_WAIT_MSA_READY_IND,
		    GTA4L_WIFI_WLFW_PHASE_BDF);
	case GTA4L_WIFI_WLFW_EV_BDF_DONE:
		return wifi_wlfw_advance(state, GTA4L_WIFI_WLFW_PHASE_BDF,
		    GTA4L_WIFI_WLFW_PHASE_CAL_REPORT);
	case GTA4L_WIFI_WLFW_EV_CAL_DONE:
		return wifi_wlfw_advance(state,
		    GTA4L_WIFI_WLFW_PHASE_CAL_REPORT,
		    GTA4L_WIFI_WLFW_PHASE_WAIT_FW_READY_IND);
	case GTA4L_WIFI_WLFW_EV_FW_READY_IND:
		return wifi_wlfw_advance(state,
		    GTA4L_WIFI_WLFW_PHASE_WAIT_FW_READY_IND,
		    GTA4L_WIFI_WLFW_PHASE_WLAN_CFG);
	case GTA4L_WIFI_WLFW_EV_WLAN_CFG_DONE:
		return wifi_wlfw_advance(state,
		    GTA4L_WIFI_WLFW_PHASE_WLAN_CFG,
		    GTA4L_WIFI_WLFW_PHASE_WLAN_MODE);
	case GTA4L_WIFI_WLFW_EV_WLAN_MODE_DONE:
		return wifi_wlfw_advance(state,
		    GTA4L_WIFI_WLFW_PHASE_WLAN_MODE,
		    GTA4L_WIFI_WLFW_PHASE_READY);
	default:
		state->phase = GTA4L_WIFI_WLFW_PHASE_FAILED;
		state->failed = 1u;
		return GTA4L_WIFI_FORMAT;
	}
}

/* ---- qsmmu-v500 stage-1 page table builder ---------------------------- */
int
gta4l_wifi_smmu_init(struct gta4l_wifi_smmu_tables *tables, uint64_t l1_pa,
    uint64_t l2_pa, const uint64_t l3_pa[GTA4L_WIFI_SMMU_L3_PAGES])
{
	uint64_t all[2u + GTA4L_WIFI_SMMU_L3_PAGES];
	size_t total = 2u + GTA4L_WIFI_SMMU_L3_PAGES;
	size_t i;
	size_t j;

	if (tables == NULL || l3_pa == NULL) {
		return GTA4L_WIFI_FORMAT;
	}
	all[0] = l1_pa;
	all[1] = l2_pa;
	for (i = 0; i < GTA4L_WIFI_SMMU_L3_PAGES; i++) {
		all[2u + i] = l3_pa[i];
	}
	for (i = 0; i < total; i++) {
		if (all[i] == 0u ||
		    (all[i] & (GTA4L_WIFI_SMMU_PAGE_SIZE - 1u)) != 0u ||
		    (all[i] & ~GTA4L_WIFI_SMMU_PTE_ADDR_MASK) != 0u) {
			return GTA4L_WIFI_FORMAT;
		}
		for (j = i + 1u; j < total; j++) {
			if (all[i] == all[j]) {
				return GTA4L_WIFI_FORMAT;
			}
		}
	}
	memset(tables, 0, sizeof(*tables));
	tables->l1_pa = l1_pa;
	tables->l2_pa = l2_pa;
	for (i = 0; i < GTA4L_WIFI_SMMU_L3_PAGES; i++) {
		tables->l3_pa[i] = l3_pa[i];
	}
	return GTA4L_WIFI_OK;
}

int
gta4l_wifi_smmu_map(struct gta4l_wifi_smmu_tables *tables, uint32_t iova_base,
    uint64_t pa_base, uint32_t bytes, uint32_t attr_index)
{
	uint64_t iova_end;
	uint64_t pa_end;
	uint32_t offset;
	uint32_t l1_index;

	if (tables == NULL || bytes == 0u ||
	    (bytes & (GTA4L_WIFI_SMMU_PAGE_SIZE - 1u)) != 0u ||
	    bytes > GTA4L_WIFI_SMMU_DMA_MAX_BYTES ||
	    (iova_base & (GTA4L_WIFI_SMMU_PAGE_SIZE - 1u)) != 0u ||
	    (pa_base & (GTA4L_WIFI_SMMU_PAGE_SIZE - 1u)) != 0u ||
	    attr_index > GTA4L_WIFI_SMMU_ATTR_INDEX_MASK ||
	    iova_base < GTA4L_WIFI_SMMU_IOVA_BASE) {
		return GTA4L_WIFI_FORMAT;
	}
	iova_end = (uint64_t)iova_base + bytes;
	if (iova_end > (uint64_t)GTA4L_WIFI_SMMU_IOVA_BASE +
	    GTA4L_WIFI_SMMU_DMA_MAX_BYTES) {
		return GTA4L_WIFI_FORMAT;
	}
	pa_end = pa_base + bytes;
	if (pa_end < pa_base || pa_end > 0x0001000000000000ull ||
	    (pa_base & ~GTA4L_WIFI_SMMU_PTE_ADDR_MASK) != 0u) {
		return GTA4L_WIFI_FORMAT;
	}
	l1_index = (uint32_t)(GTA4L_WIFI_SMMU_IOVA_BASE >> 30);
	if (l1_index >= 512u) {
		return GTA4L_WIFI_FORMAT;
	}
	tables->l1[l1_index] = (tables->l2_pa & GTA4L_WIFI_SMMU_PTE_ADDR_MASK) |
	    GTA4L_WIFI_SMMU_TABLE_DESCRIPTOR;
	for (offset = 0; offset < bytes; offset += GTA4L_WIFI_SMMU_PAGE_SIZE) {
		uint64_t iova = (uint64_t)iova_base + offset;
		uint64_t pa = pa_base + offset;
		uint32_t l2_index = (uint32_t)((iova >> 21) & 0x1ffu);
		uint32_t l3_page = (uint32_t)(
		    (iova - GTA4L_WIFI_SMMU_IOVA_BASE) / 0x00200000ull);
		uint32_t l3_index = (uint32_t)((iova >> 12) & 0x1ffu);
		uint64_t pte;

		if (l3_page >= GTA4L_WIFI_SMMU_L3_PAGES) {
			return GTA4L_WIFI_FORMAT;
		}
		tables->l2[l2_index] =
		    (tables->l3_pa[l3_page] & GTA4L_WIFI_SMMU_PTE_ADDR_MASK) |
		    GTA4L_WIFI_SMMU_TABLE_DESCRIPTOR;
		pte = (pa & GTA4L_WIFI_SMMU_PTE_ADDR_MASK) |
		    GTA4L_WIFI_SMMU_PTE_VALID |
		    GTA4L_WIFI_SMMU_PTE_TABLE_OR_PAGE |
		    GTA4L_WIFI_SMMU_PTE_AF |
		    GTA4L_WIFI_SMMU_PTE_SH_INNER |
		    GTA4L_WIFI_SMMU_PTE_NG |
		    GTA4L_WIFI_SMMU_PTE_AP_UNPRIV |
		    GTA4L_WIFI_SMMU_PTE_PXN | GTA4L_WIFI_SMMU_PTE_UXN |
		    ((uint64_t)attr_index << 2);
		tables->l3[l3_page][l3_index] = pte;
	}
	return GTA4L_WIFI_OK;
}

int
gta4l_wifi_smmu_translate(const struct gta4l_wifi_smmu_tables *tables,
    uint32_t iova, uint64_t *pa)
{
	uint64_t entry;
	uint64_t iova64 = iova;
	uint32_t l1_index;
	uint32_t l2_index;
	uint32_t l3_page;
	uint32_t l3_index;

	if (tables == NULL || pa == NULL ||
	    iova < GTA4L_WIFI_SMMU_IOVA_BASE ||
	    iova64 >= (uint64_t)GTA4L_WIFI_SMMU_IOVA_BASE +
	    GTA4L_WIFI_SMMU_DMA_MAX_BYTES) {
		return GTA4L_WIFI_BOUNDS;
	}
	l1_index = (uint32_t)(GTA4L_WIFI_SMMU_IOVA_BASE >> 30);
	entry = tables->l1[l1_index];
	if ((entry & GTA4L_WIFI_SMMU_TABLE_DESCRIPTOR) !=
	    GTA4L_WIFI_SMMU_TABLE_DESCRIPTOR ||
	    (entry & GTA4L_WIFI_SMMU_PTE_ADDR_MASK) != tables->l2_pa) {
		return GTA4L_WIFI_ABSENT;
	}
	l2_index = (uint32_t)((iova64 >> 21) & 0x1ffu);
	l3_page = (uint32_t)((iova64 - GTA4L_WIFI_SMMU_IOVA_BASE) /
	    0x00200000ull);
	if (l3_page >= GTA4L_WIFI_SMMU_L3_PAGES) {
		return GTA4L_WIFI_ABSENT;
	}
	entry = tables->l2[l2_index];
	if ((entry & GTA4L_WIFI_SMMU_TABLE_DESCRIPTOR) !=
	    GTA4L_WIFI_SMMU_TABLE_DESCRIPTOR ||
	    (entry & GTA4L_WIFI_SMMU_PTE_ADDR_MASK) !=
	    tables->l3_pa[l3_page]) {
		return GTA4L_WIFI_ABSENT;
	}
	l3_index = (uint32_t)((iova64 >> 12) & 0x1ffu);
	entry = tables->l3[l3_page][l3_index];
	if ((entry & GTA4L_WIFI_SMMU_PTE_VALID) == 0u) {
		return GTA4L_WIFI_ABSENT;
	}
	*pa = (entry & GTA4L_WIFI_SMMU_PTE_ADDR_MASK) | (iova & 0xfffu);
	return GTA4L_WIFI_OK;
}

/* ---- W1 read-only probe helpers --------------------------------------- */
uint64_t
gta4l_wifi_scm_function(uint32_t owner, uint32_t service, uint32_t command,
    int fast)
{
	uint64_t value = GTA4L_WIFI_SCM_SMC64 |
	    ((uint64_t)(owner & 0x3fu) << 24) |
	    ((uint64_t)(service & 0xffu) << 8) | (command & 0xffu);

	if (fast != 0) {
		value |= GTA4L_WIFI_SCM_FAST_CALL;
	}
	return value;
}

void
gta4l_wifi_scm_is_call_available(uint32_t service, uint32_t command,
    struct gta4l_wifi_scm_call *call)
{
	if (call == NULL) {
		return;
	}
	memset(call, 0, sizeof(*call));
	call->function = gta4l_wifi_scm_function(GTA4L_WIFI_SCM_OWNER_SIP,
	    GTA4L_WIFI_SCM_SVC_INFO, GTA4L_WIFI_SCM_INFO_IS_CALL_AVAIL, 1);
	call->arginfo = 1u;
	call->args[0] = ((uint64_t)GTA4L_WIFI_SCM_OWNER_SIP << 24) |
	    ((uint64_t)(service & 0xffu) << 8) | (command & 0xffu);
}

void
gta4l_wifi_scm_pas_supported(uint32_t pas_id,
    struct gta4l_wifi_scm_call *call)
{
	if (call == NULL) {
		return;
	}
	memset(call, 0, sizeof(*call));
	call->function = gta4l_wifi_scm_function(GTA4L_WIFI_SCM_OWNER_SIP,
	    GTA4L_WIFI_SCM_SVC_PIL, GTA4L_WIFI_SCM_PAS_IS_SUPPORTED, 0);
	call->arginfo = 1u;
	call->args[0] = pas_id;
}

int
gta4l_wifi_scm_result_supported(int64_t status, uint64_t result)
{
	return status == 0 && result != 0u;
}

int
gta4l_wifi_glink_descriptor_parse(const uint8_t *data, size_t length,
    uint32_t tx_bytes, uint32_t rx_bytes,
    struct gta4l_wifi_glink_descriptor *descriptor)
{
	if (data == NULL || descriptor == NULL ||
	    length < GTA4L_WIFI_GLINK_DESC_BYTES) {
		return GTA4L_WIFI_FORMAT;
	}
	memset(descriptor, 0, sizeof(*descriptor));
	descriptor->tx_tail = wifi_get32(data + 0);
	descriptor->tx_head = wifi_get32(data + 4);
	descriptor->rx_tail = wifi_get32(data + 8);
	descriptor->rx_head = wifi_get32(data + 12);
	descriptor->bounded = (tx_bytes != 0u && rx_bytes != 0u &&
	    descriptor->tx_tail < tx_bytes &&
	    descriptor->tx_head < tx_bytes &&
	    descriptor->rx_tail < rx_bytes &&
	    descriptor->rx_head < rx_bytes) ? 1u : 0u;
	return GTA4L_WIFI_OK;
}

int
gta4l_wifi_smmu_smr_matches(uint32_t smr, uint16_t sid)
{
	uint32_t mask;

	if ((smr & GTA4L_WIFI_SMMU_SMR_VALID) == 0u) {
		return 0;
	}
	mask = (smr >> GTA4L_WIFI_SMMU_SMR_MASK_SHIFT) &
	    GTA4L_WIFI_SMMU_SMR_ID_MASK;
	return ((((uint32_t)sid ^ smr) & ~mask &
	    GTA4L_WIFI_SMMU_SMR_ID_MASK) == 0u) ? 1 : 0;
}

int
gta4l_wifi_smmu_scan_init(struct gta4l_wifi_smmu_scan *scan,
    uint32_t scr0, uint32_t id0, uint32_t id1, uint32_t id2)
{
	uint32_t nsmrg;
	uint32_t numcb;
	uint32_t numpage;
	uint32_t pgshift;
	uint32_t gr1;
	uint32_t last_base;

	if (scan == NULL) {
		return GTA4L_WIFI_FORMAT;
	}
	memset(scan, 0, sizeof(*scan));
	scan->scr0 = scr0;
	scan->id0 = id0;
	scan->id1 = id1;
	scan->id2 = id2;
	scan->free_smr = -1;
	scan->free_cb = -1;
	scan->match_index = 0xffffffffu;
	nsmrg = id0 & GTA4L_WIFI_SMMU_ID0_NUMSMRG_MASK;
	if (nsmrg > GTA4L_WIFI_SMMU_MAX_STREAMS) {
		nsmrg = GTA4L_WIFI_SMMU_MAX_STREAMS;
	}
	numcb = id1 & GTA4L_WIFI_SMMU_ID1_NUMCB_MASK;
	pgshift = (id1 & GTA4L_WIFI_SMMU_ID1_PAGESIZE) != 0u ? 16u : 12u;
	numpage = 1u << (((id1 >> GTA4L_WIFI_SMMU_ID1_NUMPAGENDXB_SHIFT) &
	    GTA4L_WIFI_SMMU_ID1_NUMPAGENDXB_MASK) + 1u);
	gr1 = 1u << pgshift;
	scan->nsmrg = nsmrg;
	scan->numcb = numcb;
	scan->pgshift = pgshift;
	scan->numpage = numpage;
	scan->gr1_offset = gr1;
	scan->layout_valid = 0u;
	if (numcb == 0u || numcb > GTA4L_WIFI_SMMU_MAX_CB ||
	    nsmrg == 0u) {
		return GTA4L_WIFI_OK;
	}
	last_base = (numpage + numcb - 1u) << pgshift;
	if (last_base < (numpage << pgshift) ||
	    last_base + 0x100u > GTA4L_WIFI_SMMU_SIZE ||
	    gr1 + GTA4L_WIFI_SMMU_GR1_CBA2R(numcb) > GTA4L_WIFI_SMMU_SIZE) {
		return GTA4L_WIFI_OK;
	}
	scan->layout_valid = 1u;
	return GTA4L_WIFI_OK;
}

void
gta4l_wifi_smmu_scan_smr(struct gta4l_wifi_smmu_scan *scan,
    uint32_t index, uint32_t smr, uint32_t s2cr)
{
	uint32_t type;
	uint32_t cb;

	if (scan == NULL || index >= scan->nsmrg) {
		return;
	}
	if ((smr & GTA4L_WIFI_SMMU_SMR_VALID) == 0u) {
		if (scan->free_smr < 0) {
			scan->free_smr = (int32_t)index;
			scan->free_smr_s2cr = s2cr;
		}
		return;
	}
	scan->valid_smrs++;
	if (gta4l_wifi_smmu_smr_matches(smr,
	    (uint16_t)GTA4L_WIFI_SMMU_SID)) {
		if (scan->matching_smrs == 0u) {
			scan->match_index = index;
			scan->match_smr = smr;
			scan->match_s2cr = s2cr;
			scan->match_type = (s2cr >>
			    GTA4L_WIFI_SMMU_S2CR_TYPE_SHIFT) &
			    GTA4L_WIFI_SMMU_S2CR_TYPE_MASK;
			scan->match_cb = s2cr &
			    GTA4L_WIFI_SMMU_S2CR_CBNDX_MASK;
		}
		scan->matching_smrs++;
	}
	type = (s2cr >> GTA4L_WIFI_SMMU_S2CR_TYPE_SHIFT) &
	    GTA4L_WIFI_SMMU_S2CR_TYPE_MASK;
	if (type == GTA4L_WIFI_SMMU_TYPE_TRANSLATE) {
		cb = s2cr & GTA4L_WIFI_SMMU_S2CR_CBNDX_MASK;
		if (cb < GTA4L_WIFI_SMMU_MAX_CB) {
			scan->cb_used[cb >> 5] |= 1u << (cb & 31u);
		}
	}
}

void
gta4l_wifi_smmu_scan_cb(struct gta4l_wifi_smmu_scan *scan,
    uint32_t cb, uint32_t cbar, uint32_t cba2r, uint32_t sctlr)
{
	(void)cba2r;
	if (scan == NULL || cb >= scan->numcb ||
	    cb >= GTA4L_WIFI_SMMU_MAX_CB) {
		return;
	}
	scan->cb_scanned++;
	if (cbar != 0u || (sctlr & GTA4L_WIFI_SMMU_SCTLR_M) != 0u) {
		scan->cb_busy[cb >> 5] |= 1u << (cb & 31u);
	}
}

uint32_t
gta4l_wifi_smmu_scan_cb_base(const struct gta4l_wifi_smmu_scan *scan,
    uint32_t cb)
{
	if (scan == NULL || scan->layout_valid == 0u ||
	    cb >= scan->numcb) {
		return 0u;
	}
	return (scan->numpage + cb) << scan->pgshift;
}

void
gta4l_wifi_smmu_scan_finish(struct gta4l_wifi_smmu_scan *scan)
{
	uint32_t cb;

	if (scan == NULL) {
		return;
	}
	scan->free_cb = -1;
	if (scan->layout_valid == 0u) {
		return;
	}
	for (cb = 0; cb < scan->numcb; cb++) {
		uint32_t word = cb >> 5;
		uint32_t bit = 1u << (cb & 31u);

		if ((scan->cb_used[word] & bit) == 0u &&
		    (scan->cb_busy[word] & bit) == 0u) {
			scan->free_cb = (int32_t)cb;
			return;
		}
	}
}

/* ---- firmware SHA-256 and pinned manifest ----------------------------- */
static const uint32_t wifi_sha256_k[64] = {
	0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
	0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
	0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
	0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
	0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
	0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
	0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
	0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
	0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
	0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
	0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
	0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
	0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
	0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
	0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
	0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static uint32_t
wifi_rotr32(uint32_t value, unsigned int count)
{
	return (value >> count) | (value << (32u - count));
}

static void
wifi_sha256_transform(uint32_t state[8], const uint8_t block[64])
{
	uint32_t w[64];
	uint32_t a;
	uint32_t b;
	uint32_t c;
	uint32_t d;
	uint32_t e;
	uint32_t f;
	uint32_t g;
	uint32_t h;
	unsigned int i;

	for (i = 0; i < 16u; i++) {
		w[i] = ((uint32_t)block[i * 4u] << 24) |
		    ((uint32_t)block[i * 4u + 1u] << 16) |
		    ((uint32_t)block[i * 4u + 2u] << 8) |
		    (uint32_t)block[i * 4u + 3u];
	}
	for (i = 16u; i < 64u; i++) {
		uint32_t s0 = wifi_rotr32(w[i - 15u], 7u) ^
		    wifi_rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3);
		uint32_t s1 = wifi_rotr32(w[i - 2u], 17u) ^
		    wifi_rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10);

		w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
	}
	a = state[0];
	b = state[1];
	c = state[2];
	d = state[3];
	e = state[4];
	f = state[5];
	g = state[6];
	h = state[7];
	for (i = 0; i < 64u; i++) {
		uint32_t s1 = wifi_rotr32(e, 6u) ^ wifi_rotr32(e, 11u) ^
		    wifi_rotr32(e, 25u);
		uint32_t ch = (e & f) ^ (~e & g);
		uint32_t temp1 = h + s1 + ch + wifi_sha256_k[i] + w[i];
		uint32_t s0 = wifi_rotr32(a, 2u) ^ wifi_rotr32(a, 13u) ^
		    wifi_rotr32(a, 22u);
		uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
		uint32_t temp2 = s0 + maj;

		h = g;
		g = f;
		f = e;
		e = d + temp1;
		d = c;
		c = b;
		b = a;
		a = temp1 + temp2;
	}
	state[0] += a;
	state[1] += b;
	state[2] += c;
	state[3] += d;
	state[4] += e;
	state[5] += f;
	state[6] += g;
	state[7] += h;
}

void
gta4l_wifi_sha256_init(struct gta4l_wifi_sha256_ctx *ctx)
{
	if (ctx == NULL) {
		return;
	}
	ctx->state[0] = 0x6a09e667u;
	ctx->state[1] = 0xbb67ae85u;
	ctx->state[2] = 0x3c6ef372u;
	ctx->state[3] = 0xa54ff53au;
	ctx->state[4] = 0x510e527fu;
	ctx->state[5] = 0x9b05688cu;
	ctx->state[6] = 0x1f83d9abu;
	ctx->state[7] = 0x5be0cd19u;
	ctx->total = 0u;
	ctx->used = 0u;
}

void
gta4l_wifi_sha256_update(struct gta4l_wifi_sha256_ctx *ctx,
    const uint8_t *data, size_t length)
{
	if (ctx == NULL || (data == NULL && length != 0u)) {
		return;
	}
	ctx->total += length;
	while (length != 0u) {
		size_t take = sizeof(ctx->buffer) - ctx->used;

		if (take > length) {
			take = length;
		}
		memcpy(ctx->buffer + ctx->used, data, take);
		ctx->used += (uint32_t)take;
		data += take;
		length -= take;
		if (ctx->used == sizeof(ctx->buffer)) {
			wifi_sha256_transform(ctx->state, ctx->buffer);
			ctx->used = 0u;
		}
	}
}

void
gta4l_wifi_sha256_final(struct gta4l_wifi_sha256_ctx *ctx,
    uint8_t digest[32])
{
	uint64_t bits;
	uint8_t pad[72];
	size_t pad_length;
	unsigned int i;

	if (ctx == NULL || digest == NULL) {
		return;
	}
	bits = ctx->total * 8u;
	pad_length = (ctx->used < 56u) ? (56u - ctx->used) :
	    (120u - ctx->used);
	memset(pad, 0, sizeof(pad));
	pad[0] = 0x80u;
	for (i = 0; i < 8u; i++) {
		pad[pad_length + i] = (uint8_t)(bits >> (56u - 8u * i));
	}
	gta4l_wifi_sha256_update(ctx, pad, pad_length + 8u);
	for (i = 0; i < 8u; i++) {
		digest[i * 4u] = (uint8_t)(ctx->state[i] >> 24);
		digest[i * 4u + 1u] = (uint8_t)(ctx->state[i] >> 16);
		digest[i * 4u + 2u] = (uint8_t)(ctx->state[i] >> 8);
		digest[i * 4u + 3u] = (uint8_t)ctx->state[i];
	}
}

void
gta4l_wifi_sha256(const uint8_t *data, size_t length, uint8_t digest[32])
{
	struct gta4l_wifi_sha256_ctx ctx;

	gta4l_wifi_sha256_init(&ctx);
	gta4l_wifi_sha256_update(&ctx, data, length);
	gta4l_wifi_sha256_final(&ctx, digest);
}

const struct gta4l_wifi_firmware_pin gta4l_wifi_firmware_pins[] = {
	{
		.name = "wlanmdsp.mbn",
		.bytes = 3834560u,
		.sha256 = {
			0xaa, 0x26, 0x2b, 0xdc, 0x48, 0x39, 0x97, 0xa0,
			0x86, 0x50, 0x41, 0xe1, 0x91, 0x22, 0x0e, 0x28,
			0xde, 0x77, 0x0a, 0xe0, 0x7b, 0x9a, 0xf1, 0x5e,
			0x49, 0x14, 0x58, 0xc8, 0xac, 0xc8, 0x64, 0x9d
		}
	},
	{
		.name = "bdwlan.bin",
		.bytes = 26328u,
		.sha256 = {
			0xa1, 0x8a, 0x7f, 0xce, 0x95, 0x4c, 0xa5, 0xb4,
			0xe7, 0x75, 0x8a, 0x48, 0x53, 0x84, 0x4d, 0x1b,
			0xdc, 0x48, 0xe9, 0xdb, 0xec, 0x79, 0x3c, 0x54,
			0x35, 0x6e, 0x46, 0x67, 0xc4, 0x48, 0x34, 0xe8
		}
	},
	{
		.name = "modemuw.jsn",
		.bytes = 713u,
		.sha256 = {
			0xe7, 0x5d, 0x94, 0xb6, 0x1d, 0xf3, 0xe8, 0x6c,
			0x5b, 0x3f, 0x7a, 0x97, 0x6d, 0x93, 0xf7, 0x26,
			0xcb, 0x85, 0xf2, 0xb8, 0x97, 0xa8, 0xea, 0x80,
			0xa0, 0x92, 0x4b, 0x9b, 0xb9, 0xc1, 0xa3, 0xbf
		}
	},
	{
		.name = "modemr.jsn",
		.bytes = 562u,
		.sha256 = {
			0xd9, 0xfb, 0x1c, 0xfc, 0x18, 0x04, 0x92, 0x36,
			0x99, 0xb9, 0x71, 0xd0, 0xe0, 0x4d, 0x85, 0x81,
			0x03, 0xec, 0x71, 0xff, 0x52, 0x8d, 0x9f, 0xd1,
			0x51, 0xe4, 0x72, 0x5e, 0x0f, 0x35, 0x4e, 0xb7
		}
	},
	{
		.name = "modem_pr/mcfg/configs/mcfg_hw/mbn_hw.txt",
		.bytes = 0u,
		.sha256 = {
			0xe3, 0xb0, 0xc4, 0x42, 0x98, 0xfc, 0x1c, 0x14,
			0x9a, 0xfb, 0xf4, 0xc8, 0x99, 0x6f, 0xb9, 0x24,
			0x27, 0xae, 0x41, 0xe4, 0x64, 0x9b, 0x93, 0x4c,
			0xa4, 0x95, 0x99, 0x1b, 0x78, 0x52, 0xb8, 0x55
		}
	},
	{
		.name = "modem_pr/mcfg/configs/mcfg_sw/mbn_sw.dig",
		.bytes = 32u,
		.sha256 = {
			0x94, 0x46, 0xce, 0x0f, 0xc2, 0x23, 0x7e, 0x7f,
			0x3b, 0x84, 0x6b, 0x6b, 0xf1, 0xae, 0xc7, 0xc9,
			0xb3, 0x7d, 0xb6, 0xff, 0x46, 0x8d, 0x39, 0x9a,
			0x5d, 0x91, 0x6a, 0x5f, 0x12, 0x0d, 0xaf, 0x44
		}
	},
	{
		.name = "modem_pr/mcfg/configs/mcfg_sw/mbn_sw.txt",
		.bytes = 94u,
		.sha256 = {
			0x6e, 0xcc, 0xd3, 0x7a, 0x12, 0x8e, 0x46, 0xe9,
			0xb0, 0x80, 0xeb, 0x05, 0xe8, 0x53, 0xcd, 0x34,
			0x89, 0x82, 0xca, 0xe4, 0xff, 0xad, 0x4b, 0x2d,
			0xba, 0xb4, 0xa5, 0x64, 0xa1, 0x04, 0x76, 0x0d
		}
	},
	{
		.name = "modem_pr/mcfg/configs/mcfg_sw/oem_ato.txt",
		.bytes = 0u,
		.sha256 = {
			0xe3, 0xb0, 0xc4, 0x42, 0x98, 0xfc, 0x1c, 0x14,
			0x9a, 0xfb, 0xf4, 0xc8, 0x99, 0x6f, 0xb9, 0x24,
			0x27, 0xae, 0x41, 0xe4, 0x64, 0x9b, 0x93, 0x4c,
			0xa4, 0x95, 0x99, 0x1b, 0x78, 0x52, 0xb8, 0x55
		}
	},
	{
		.name = "modem_pr/mcfg/configs/mcfg_sw/generic/korea/lgu/commerci/mcfg_sw.mbn",
		.bytes = 15532u,
		.sha256 = {
			0xbf, 0x9a, 0x23, 0x26, 0x27, 0x84, 0xa4, 0x4e,
			0x8a, 0x5c, 0x33, 0xb5, 0x80, 0x0c, 0xf9, 0xee,
			0x3d, 0x69, 0xe1, 0x8a, 0xa0, 0x17, 0x91, 0x43,
			0x15, 0x83, 0x41, 0xe4, 0x52, 0x36, 0xe2, 0xd2
		}
	},
	{
		.name = "modem_pr/mcfg/configs/mcfg_sw/generic/korea/lgu/commerci/mcfg_sw.uns",
		.bytes = 15532u,
		.sha256 = {
			0x0d, 0x74, 0xf6, 0x3f, 0x12, 0xa0, 0x87, 0x3b,
			0x2b, 0x55, 0x8d, 0x4d, 0x37, 0xaf, 0x68, 0x88,
			0xe4, 0x62, 0x8c, 0x71, 0x8f, 0xda, 0x3a, 0xd6,
			0xe0, 0x21, 0x22, 0x07, 0x43, 0x54, 0xbd, 0x1e
		}
	},
	{
		.name = "modem_pr/mcfg/configs/mcfg_sw/generic/korea/tta/commerci/mcfg_sw.mbn",
		.bytes = 15524u,
		.sha256 = {
			0xd8, 0x49, 0xd9, 0x65, 0xa8, 0xd3, 0x90, 0xf7,
			0x8c, 0x6d, 0xff, 0x0f, 0x20, 0x9a, 0x90, 0xc1,
			0x7a, 0x88, 0x56, 0xe2, 0x4d, 0x66, 0xf5, 0xc9,
			0x28, 0xcb, 0xeb, 0x47, 0x0c, 0x13, 0xad, 0xdd
		}
	},
	{
		.name = "modem_pr/mcfg/configs/mcfg_sw/generic/korea/tta/commerci/mcfg_sw.uns",
		.bytes = 15524u,
		.sha256 = {
			0x33, 0x4c, 0x16, 0x0a, 0xff, 0xfb, 0x19, 0x0b,
			0x4b, 0xda, 0xd2, 0x90, 0x11, 0xa6, 0x7c, 0xa7,
			0x57, 0x95, 0xd3, 0x6a, 0x42, 0x60, 0x59, 0x06,
			0x85, 0xd0, 0x82, 0x27, 0x9c, 0xf7, 0x3f, 0x74
		}
	}
};
const size_t gta4l_wifi_firmware_pin_count =
    sizeof(gta4l_wifi_firmware_pins) / sizeof(gta4l_wifi_firmware_pins[0]);

static char
wifi_ascii_lower(char c)
{
	if (c >= 'A' && c <= 'Z') {
		return (char)(c - 'A' + 'a');
	}
	return c;
}

static int
wifi_name_equal(const char *left, const char *right)
{
	size_t i = 0u;

	if (left == NULL || right == NULL) {
		return 0;
	}
	while (left[i] != '\0' && right[i] != '\0') {
		if (wifi_ascii_lower(left[i]) != wifi_ascii_lower(right[i])) {
			return 0;
		}
		i++;
	}
	return left[i] == '\0' && right[i] == '\0';
}

const struct gta4l_wifi_firmware_pin *
gta4l_wifi_firmware_pin_find(const char *name)
{
	size_t i;

	if (name == NULL) {
		return NULL;
	}
	for (i = 0; i < gta4l_wifi_firmware_pin_count; i++) {
		if (wifi_name_equal(gta4l_wifi_firmware_pins[i].name, name)) {
			return &gta4l_wifi_firmware_pins[i];
		}
	}
	return NULL;
}

int
gta4l_wifi_firmware_verify(const uint8_t *data, size_t length,
    const struct gta4l_wifi_firmware_pin *pin)
{
	uint8_t digest[32];
	uint8_t difference = 0u;
	size_t i;

	if (pin == NULL || (data == NULL && length != 0u)) {
		return GTA4L_WIFI_FORMAT;
	}
	if (length != pin->bytes) {
		return GTA4L_WIFI_MISMATCH;
	}
	gta4l_wifi_sha256(data, length, digest);
	for (i = 0; i < sizeof(digest); i++) {
		difference |= (uint8_t)(digest[i] ^ pin->sha256[i]);
	}
	return difference == 0u ? GTA4L_WIFI_OK : GTA4L_WIFI_MISMATCH;
}

/* ---- W2 GPT / FAT16 / FAT32 read-only firmware transport -------------- */
static uint32_t
wifi_crc32_update(uint32_t crc, const uint8_t *data, size_t length)
{
	size_t i;
	unsigned int bit;

	for (i = 0; i < length; i++) {
		crc ^= data[i];
		for (bit = 0; bit < 8u; bit++) {
			crc = (crc & 1u) ?
			    ((crc >> 1) ^ 0xedb88320u) : (crc >> 1);
		}
	}
	return crc;
}

static int
wifi_block_read(const struct gta4l_wifi_block_io *io, uint64_t offset,
    void *destination, uint32_t bytes)
{
	if (io == NULL || io->read == NULL ||
	    (destination == NULL && bytes != 0u)) {
		return GTA4L_WIFI_FORMAT;
	}
	if (io->bytes != 0u &&
	    (offset > io->bytes || bytes > io->bytes - offset)) {
		return GTA4L_WIFI_BOUNDS;
	}
	return io->read(io->context, offset, destination, bytes) ?
	    GTA4L_WIFI_IO : GTA4L_WIFI_OK;
}

int
gta4l_wifi_gpt_find(const struct gta4l_wifi_block_io *io, const char *name,
    struct gta4l_wifi_gpt_partition *partition)
{
	uint8_t header[512];
	uint8_t entry[512];
	uint32_t header_size;
	uint32_t stored_crc;
	uint32_t crc;
	uint64_t entries_lba;
	uint32_t entry_count;
	uint32_t entry_size;
	uint32_t stored_entries_crc;
	uint32_t i;
	int status;

	if (io == NULL || name == NULL || partition == NULL) {
		return GTA4L_WIFI_FORMAT;
	}
	memset(partition, 0, sizeof(*partition));
	status = wifi_block_read(io, GTA4L_WIFI_SECTOR_BYTES, header,
	    sizeof(header));
	if (status != GTA4L_WIFI_OK) {
		return status;
	}
	if (memcmp(header, "EFI PART", 8u) != 0 ||
	    wifi_get32(header + 8) != 0x00010000u) {
		return GTA4L_WIFI_FORMAT;
	}
	header_size = wifi_get32(header + 12);
	if (header_size < 92u || header_size > sizeof(header)) {
		return GTA4L_WIFI_FORMAT;
	}
	stored_crc = wifi_get32(header + 16);
	header[16] = 0u;
	header[17] = 0u;
	header[18] = 0u;
	header[19] = 0u;
	crc = wifi_crc32_update(0xffffffffu, header, header_size) ^
	    0xffffffffu;
	if (crc != stored_crc) {
		return GTA4L_WIFI_FORMAT;
	}
	entries_lba = (uint64_t)wifi_get32(header + 72) |
	    ((uint64_t)wifi_get32(header + 76) << 32);
	entry_count = wifi_get32(header + 80);
	entry_size = wifi_get32(header + 84);
	stored_entries_crc = wifi_get32(header + 88);
	if (entry_count == 0u || entry_count > GTA4L_WIFI_GPT_MAX_ENTRIES ||
	    entry_size < 128u || entry_size > sizeof(entry) ||
	    (entry_size & 7u) != 0u) {
		return GTA4L_WIFI_FORMAT;
	}
	if (entries_lba > UINT64_MAX / GTA4L_WIFI_SECTOR_BYTES) {
		return GTA4L_WIFI_FORMAT;
	}
	{
		uint64_t bytes = (uint64_t)entry_count * entry_size;

		if (entries_lba * GTA4L_WIFI_SECTOR_BYTES >
		    UINT64_MAX - bytes) {
			return GTA4L_WIFI_FORMAT;
		}
	}
	crc = 0xffffffffu;
	for (i = 0u; i < entry_count; i++) {
		uint64_t offset = entries_lba * GTA4L_WIFI_SECTOR_BYTES +
		    (uint64_t)i * entry_size;
		char parsed[37];
		uint32_t code;
		uint32_t j;
		uint32_t out = 0u;
		uint64_t first;
		uint64_t last;

		status = wifi_block_read(io, offset, entry, entry_size);
		if (status != GTA4L_WIFI_OK) {
			return status;
		}
		crc = wifi_crc32_update(crc, entry, entry_size);
		for (j = 0u; j < 16u; j++) {
			if (entry[j] != 0u) {
				break;
			}
		}
		if (j == 16u) {
			continue;
		}
		memset(parsed, 0, sizeof(parsed));
		for (j = 0u; j < 36u; j++) {
			code = (uint32_t)entry[56u + j * 2u] |
			    ((uint32_t)entry[57u + j * 2u] << 8);
			if (code == 0u) {
				break;
			}
			if (code > 0x7eu) {
				code = (uint32_t)'?';
			}
			parsed[out++] = (char)code;
		}
		if (parsed[0] == '\0' ||
		    !wifi_name_equal(parsed, name)) {
			continue;
		}
		first = (uint64_t)wifi_get32(entry + 32) |
		    ((uint64_t)wifi_get32(entry + 36) << 32);
		last = (uint64_t)wifi_get32(entry + 40) |
		    ((uint64_t)wifi_get32(entry + 44) << 32);
		if (first > last) {
			return GTA4L_WIFI_FORMAT;
		}
		if (io->bytes != 0u) {
			uint64_t end = last + 1u;

			if (last == UINT64_MAX ||
			    end > io->bytes / GTA4L_WIFI_SECTOR_BYTES) {
				return GTA4L_WIFI_BOUNDS;
			}
		}
		partition->first_lba = first;
		partition->last_lba = last;
		partition->sector_size = GTA4L_WIFI_SECTOR_BYTES;
		memcpy(partition->name, parsed, sizeof(partition->name));
	}
	crc ^= 0xffffffffu;
	if (crc != stored_entries_crc) {
		memset(partition, 0, sizeof(*partition));
		return GTA4L_WIFI_FORMAT;
	}
	return partition->name[0] != '\0' ? GTA4L_WIFI_OK :
	    GTA4L_WIFI_ABSENT;
}

static int
wifi_fat_read(struct gta4l_wifi_fat_fs *fs, uint64_t offset,
    void *destination, uint32_t bytes)
{
	uint8_t *out = destination;

	if (fs == NULL || fs->io == NULL ||
	    (destination == NULL && bytes != 0u) ||
	    offset > fs->partition_bytes ||
	    bytes > fs->partition_bytes - offset) {
		return GTA4L_WIFI_BOUNDS;
	}
	while (bytes != 0u) {
		uint64_t sector = offset / GTA4L_WIFI_FAT_CACHE_BYTES;
		uint32_t within = (uint32_t)(offset %
		    GTA4L_WIFI_FAT_CACHE_BYTES);
		uint32_t chunk;
		int status;

		if (!fs->cache_valid || fs->cache_offset != sector) {
			uint64_t at = fs->base_offset +
			    sector * GTA4L_WIFI_FAT_CACHE_BYTES;

			status = wifi_block_read(fs->io, at, fs->cache,
			    GTA4L_WIFI_FAT_CACHE_BYTES);
			if (status != GTA4L_WIFI_OK) {
				fs->cache_valid = 0u;
				return status;
			}
			fs->cache_offset = sector;
			fs->cache_valid = 1u;
		}
		chunk = GTA4L_WIFI_FAT_CACHE_BYTES - within;
		if (chunk > bytes) {
			chunk = bytes;
		}
		memcpy(out, fs->cache + within, chunk);
		out += chunk;
		offset += chunk;
		bytes -= chunk;
	}
	return GTA4L_WIFI_OK;
}

static int
wifi_fat_valid_cluster(const struct gta4l_wifi_fat_fs *fs,
    uint32_t cluster)
{
	return cluster >= 2u && cluster <= fs->max_cluster;
}

int
gta4l_wifi_fat_mount(const struct gta4l_wifi_block_io *io,
    uint64_t partition_offset, uint64_t partition_bytes,
    struct gta4l_wifi_fat_fs *fs)
{
	uint8_t boot[GTA4L_WIFI_FAT_CACHE_BYTES];
	uint32_t bytes_per_sector;
	uint32_t sectors_per_cluster;
	uint32_t reserved;
	uint32_t fats;
	uint32_t root_entries;
	uint32_t total_sectors;
	uint32_t fat_sectors;
	uint32_t root_dir_sectors;
	uint64_t data_start;
	uint64_t clusters;
	uint64_t fat_entries;
	int status;

	if (io == NULL || io->read == NULL || fs == NULL ||
	    partition_offset > UINT64_MAX - partition_bytes) {
		return GTA4L_WIFI_FORMAT;
	}
	memset(fs, 0, sizeof(*fs));
	if (io->bytes != 0u && (partition_offset > io->bytes ||
	    partition_bytes > io->bytes - partition_offset)) {
		return GTA4L_WIFI_BOUNDS;
	}
	status = wifi_block_read(io, partition_offset, boot, sizeof(boot));
	if (status != GTA4L_WIFI_OK) {
		return status;
	}
	if (boot[510] != 0x55u || boot[511] != 0xaau) {
		return GTA4L_WIFI_FORMAT;
	}
	bytes_per_sector = wifi_get16(boot + 11);
	sectors_per_cluster = boot[13];
	reserved = wifi_get16(boot + 14);
	fats = boot[16];
	root_entries = wifi_get16(boot + 17);
	total_sectors = wifi_get16(boot + 19);
	if (total_sectors == 0u) {
		total_sectors = wifi_get32(boot + 32);
	}
	fat_sectors = wifi_get16(boot + 22);
	if (fat_sectors == 0u) {
		fat_sectors = wifi_get32(boot + 36);
	}
	if (bytes_per_sector != GTA4L_WIFI_SECTOR_BYTES ||
	    sectors_per_cluster == 0u || sectors_per_cluster > 128u ||
	    (sectors_per_cluster & (sectors_per_cluster - 1u)) != 0u ||
	    reserved == 0u || fats == 0u || fats > 2u ||
	    fat_sectors == 0u || total_sectors == 0u) {
		return GTA4L_WIFI_UNSUPPORTED;
	}
	root_dir_sectors = (root_entries * 32u + 511u) / 512u;
	data_start = (uint64_t)reserved + (uint64_t)fats * fat_sectors +
	    root_dir_sectors;
	if (data_start >= total_sectors) {
		return GTA4L_WIFI_FORMAT;
	}
	clusters = (total_sectors - data_start) / sectors_per_cluster;
	if ((uint64_t)total_sectors * GTA4L_WIFI_SECTOR_BYTES >
	    partition_bytes) {
		return GTA4L_WIFI_BOUNDS;
	}
	if (root_entries == 0u) {
		uint32_t root_cluster = wifi_get32(boot + 44);

		if (clusters < 65525u ||
		    fat_sectors != wifi_get32(boot + 36) ||
		    root_cluster < 2u ||
		    root_cluster > (uint32_t)clusters + 1u) {
			return GTA4L_WIFI_UNSUPPORTED;
		}
		fs->fat32 = 1u;
		fs->root_cluster = root_cluster;
		fat_entries = (uint64_t)fat_sectors *
		    GTA4L_WIFI_SECTOR_BYTES / 4u;
	} else {
		if (clusters < 4085u || clusters >= 65525u ||
		    fat_sectors != wifi_get16(boot + 22)) {
			return GTA4L_WIFI_UNSUPPORTED;
		}
		fs->fat32 = 0u;
		fs->root_cluster = 0u;
		fat_entries = (uint64_t)fat_sectors *
		    GTA4L_WIFI_SECTOR_BYTES / 2u;
	}
	if (fat_entries <= clusters + 1u) {
		return GTA4L_WIFI_FORMAT;
	}
	fs->io = io;
	fs->base_offset = partition_offset;
	fs->partition_bytes = partition_bytes;
	fs->bytes_per_sector = bytes_per_sector;
	fs->sectors_per_cluster = sectors_per_cluster;
	fs->cluster_bytes = bytes_per_sector * sectors_per_cluster;
	fs->reserved_sectors = reserved;
	fs->num_fats = fats;
	fs->fat_sectors = fat_sectors;
	fs->root_entries = root_entries;
	fs->total_sectors = total_sectors;
	fs->root_dir_sectors = root_dir_sectors;
	fs->data_start_sector = (uint32_t)data_start;
	fs->cluster_count = (uint32_t)clusters;
	fs->max_cluster = (uint32_t)clusters + 1u;
	fs->cache_valid = 0u;
	fs->cache_offset = 0u;
	return GTA4L_WIFI_OK;
}

static int
wifi_fat_next(struct gta4l_wifi_fat_fs *fs, uint32_t cluster,
    uint32_t *next_cluster)
{
	uint8_t raw[4];
	uint64_t offset;
	uint32_t value;
	uint32_t limit;
	uint32_t end;
	int status;

	if (!wifi_fat_valid_cluster(fs, cluster) ||
	    next_cluster == NULL) {
		return GTA4L_WIFI_FORMAT;
	}
	if (fs->fat32) {
		offset = (uint64_t)fs->reserved_sectors *
		    GTA4L_WIFI_SECTOR_BYTES + (uint64_t)cluster * 4u;
		status = wifi_fat_read(fs, offset, raw, 4u);
		if (status != GTA4L_WIFI_OK) {
			return status;
		}
		value = wifi_get32(raw) & 0x0fffffffu;
		limit = 0x0ffffff7u;
		end = 0x0ffffff8u;
	} else {
		offset = (uint64_t)fs->reserved_sectors *
		    GTA4L_WIFI_SECTOR_BYTES + (uint64_t)cluster * 2u;
		status = wifi_fat_read(fs, offset, raw, 2u);
		if (status != GTA4L_WIFI_OK) {
			return status;
		}
		value = wifi_get16(raw);
		limit = 0xfff7u;
		end = 0xfff8u;
	}
	if (value >= end) {
		*next_cluster = 0u;
		return GTA4L_WIFI_OK;
	}
	if (value == limit || !wifi_fat_valid_cluster(fs, value)) {
		return GTA4L_WIFI_FORMAT;
	}
	*next_cluster = value;
	return GTA4L_WIFI_OK;
}

struct wifi_fat_dir_iter {
	struct gta4l_wifi_fat_fs *fs;
	uint32_t fixed_root;
	uint32_t cluster;
	uint32_t byte_in_cluster;
	uint32_t root_index;
	uint32_t steps;
};

static int
wifi_fat_dir_begin(struct gta4l_wifi_fat_fs *fs, int root,
    uint32_t cluster, struct wifi_fat_dir_iter *iter)
{
	memset(iter, 0, sizeof(*iter));
	iter->fs = fs;
	if (root && !fs->fat32) {
		iter->fixed_root = 1u;
		return GTA4L_WIFI_OK;
	}
	if (!wifi_fat_valid_cluster(fs, cluster)) {
		return GTA4L_WIFI_FORMAT;
	}
	iter->cluster = cluster;
	return GTA4L_WIFI_OK;
}

static int
wifi_fat_dir_next(struct wifi_fat_dir_iter *iter, uint8_t entry[32],
    int *found)
{
	struct gta4l_wifi_fat_fs *fs = iter->fs;

	*found = 0;
	if (iter->fixed_root != 0u) {
		uint64_t offset;
		int status;

		if (iter->root_index >= fs->root_entries) {
			return GTA4L_WIFI_OK;
		}
		offset = (uint64_t)(fs->reserved_sectors +
		    fs->num_fats * fs->fat_sectors) *
		    GTA4L_WIFI_SECTOR_BYTES +
		    (uint64_t)iter->root_index * 32u;
		status = wifi_fat_read(fs, offset, entry, 32u);
		if (status != GTA4L_WIFI_OK) {
			return status;
		}
		iter->root_index++;
		*found = 1;
		return GTA4L_WIFI_OK;
	}
	while (iter->byte_in_cluster >= fs->cluster_bytes) {
		uint32_t next;
		int status = wifi_fat_next(fs, iter->cluster, &next);

		if (status != GTA4L_WIFI_OK) {
			return status;
		}
		if (next == 0u) {
			return GTA4L_WIFI_OK;
		}
		iter->cluster = next;
		iter->byte_in_cluster = 0u;
		iter->steps++;
		if (iter->steps > fs->cluster_count) {
			return GTA4L_WIFI_FORMAT;
		}
	}
	{
		uint64_t offset = (uint64_t)(fs->data_start_sector +
		    (iter->cluster - 2u) * fs->sectors_per_cluster) *
		    GTA4L_WIFI_SECTOR_BYTES + iter->byte_in_cluster;
		int status = wifi_fat_read(fs, offset, entry, 32u);

		if (status != GTA4L_WIFI_OK) {
			return status;
		}
		iter->byte_in_cluster += 32u;
		*found = 1;
	}
	return GTA4L_WIFI_OK;
}

static int
wifi_fat_component_name(const char *component, size_t length,
    uint8_t out[11])
{
	size_t base = 0u;
	size_t ext = 0u;
	size_t i;
	int dot = 0;

	if (length == 0u || length > 12u) {
		return GTA4L_WIFI_FORMAT;
	}
	memset(out, ' ', 11u);
	for (i = 0u; i < length; i++) {
		char c = component[i];

		if (c == '.') {
			if (dot != 0 || base == 0u) {
				return GTA4L_WIFI_FORMAT;
			}
			dot = 1;
			continue;
		}
		if (c >= 'a' && c <= 'z') {
			c = (char)(c - 'a' + 'A');
		}
		if (c < 0x20 || c > 0x7e || c == ' ' || c == '/' ||
		    c == '\\') {
			return GTA4L_WIFI_FORMAT;
		}
		if (dot == 0) {
			if (base >= 8u) {
				return GTA4L_WIFI_FORMAT;
			}
			out[base++] = (uint8_t)c;
		} else {
			if (ext >= 3u) {
				return GTA4L_WIFI_FORMAT;
			}
			out[8u + ext++] = (uint8_t)c;
		}
	}
	return base != 0u ? GTA4L_WIFI_OK : GTA4L_WIFI_FORMAT;
}

static int
wifi_fat_lookup(struct gta4l_wifi_fat_fs *fs, int root,
    uint32_t start_cluster, const char *component, size_t length,
    int last, struct gta4l_wifi_fat_file *file, uint32_t *next_cluster)
{
	uint8_t wanted[11];
	uint8_t entry[32];
	struct wifi_fat_dir_iter iter;
	int status;

	status = wifi_fat_component_name(component, length, wanted);
	if (status != GTA4L_WIFI_OK) {
		return status;
	}
	status = wifi_fat_dir_begin(fs, root, start_cluster, &iter);
	if (status != GTA4L_WIFI_OK) {
		return status;
	}
	for (;;) {
		int found = 0;
		int directory;
		uint32_t cluster;
		uint32_t bytes;
		uint8_t attr;

		status = wifi_fat_dir_next(&iter, entry, &found);
		if (status != GTA4L_WIFI_OK || found == 0) {
			return status != GTA4L_WIFI_OK ? status :
			    GTA4L_WIFI_ABSENT;
		}
		if (entry[0] == 0x00u) {
			return GTA4L_WIFI_ABSENT;
		}
		if (entry[0] == 0xe5u) {
			continue;
		}
		attr = entry[11];
		if ((attr & 0x3fu) == 0x0fu || (attr & 0x08u) != 0u) {
			continue;
		}
		if (memcmp(entry, wanted, 11u) != 0) {
			continue;
		}
		directory = (attr & 0x10u) != 0u;
		cluster = wifi_get16(entry + 26);
		if (fs->fat32) {
			cluster |= (uint32_t)wifi_get16(entry + 20) << 16;
		}
		bytes = wifi_get32(entry + 28);
		if (!last) {
			if (!directory ||
			    !wifi_fat_valid_cluster(fs, cluster)) {
				return GTA4L_WIFI_ABSENT;
			}
			*next_cluster = cluster;
			return GTA4L_WIFI_OK;
		}
		if (directory) {
			return GTA4L_WIFI_ABSENT;
		}
		file->first_cluster = cluster;
		file->bytes = bytes;
		file->attr = attr;
		return GTA4L_WIFI_OK;
	}
}

static int
wifi_fat_open(struct gta4l_wifi_fat_fs *fs, const char *path,
    struct gta4l_wifi_fat_file *file)
{
	char buffer[128];
	size_t length;
	size_t at = 0u;
	int components = 0;
	int root = 1;
	uint32_t cluster = fs != NULL ? fs->root_cluster : 0u;
	int status;

	if (fs == NULL || path == NULL || file == NULL) {
		return GTA4L_WIFI_FORMAT;
	}
	length = strlen(path);
	if (length == 0u || length >= sizeof(buffer)) {
		return GTA4L_WIFI_FORMAT;
	}
	memcpy(buffer, path, length + 1u);
	while (at < length) {
		size_t start = at;
		size_t component_length;
		int next_root;
		uint32_t next_cluster = 0u;
		int last;

		while (at < length && buffer[at] != '/') {
			at++;
		}
		if (at == start) {
			return GTA4L_WIFI_FORMAT;
		}
		component_length = at - start;
		last = (at == length) ? 1 : 0;
		if (!last) {
			buffer[at] = '\0';
			/* component starts at start, length known */
		}
		if (components >=
		    (int)GTA4L_WIFI_FAT_MAX_PATH_COMPONENTS) {
			return GTA4L_WIFI_FORMAT;
		}
		status = wifi_fat_lookup(fs, root, cluster,
		    buffer + start, component_length, last, file,
		    &next_cluster);
		if (status != GTA4L_WIFI_OK) {
			return status;
		}
		components++;
		if (last) {
			if (file->bytes != 0u &&
			    !wifi_fat_valid_cluster(fs,
			    file->first_cluster)) {
				return GTA4L_WIFI_FORMAT;
			}
			return GTA4L_WIFI_OK;
		}
		if (at < length) {
			at++;
			if (at >= length) {
				return GTA4L_WIFI_FORMAT;
			}
		}
		next_root = 0;
		root = next_root;
		cluster = next_cluster;
	}
	return GTA4L_WIFI_FORMAT;
}

int
gta4l_wifi_fat_find(struct gta4l_wifi_fat_fs *fs, const char *path,
    struct gta4l_wifi_fat_file *file)
{
	return wifi_fat_open(fs, path, file);
}

int
gta4l_wifi_fat_read_pinned(struct gta4l_wifi_fat_fs *fs, const char *path,
    uint8_t *destination, uint32_t capacity,
    const struct gta4l_wifi_firmware_pin *pin, uint32_t *bytes_out)
{
	struct gta4l_wifi_fat_file file;
	struct gta4l_wifi_sha256_ctx hash;
	uint8_t buffer[GTA4L_WIFI_FAT_CACHE_BYTES];
	uint8_t digest[32];
	uint32_t remaining;
	uint32_t written = 0u;
	uint32_t cluster;
	uint32_t steps = 0u;
	uint8_t difference = 0u;
	size_t i;
	int status;

	if (fs == NULL || path == NULL || pin == NULL) {
		return GTA4L_WIFI_FORMAT;
	}
	if (destination != NULL && capacity < pin->bytes) {
		return GTA4L_WIFI_BOUNDS;
	}
	status = wifi_fat_open(fs, path, &file);
	if (status != GTA4L_WIFI_OK) {
		return status;
	}
	if (file.bytes != pin->bytes) {
		return GTA4L_WIFI_MISMATCH;
	}
	gta4l_wifi_sha256_init(&hash);
	remaining = file.bytes;
	cluster = file.first_cluster;
	while (remaining != 0u) {
		uint32_t in_cluster = 0u;
		uint32_t cluster_left = remaining;

		if (cluster_left > fs->cluster_bytes) {
			cluster_left = fs->cluster_bytes;
		}
		if (!wifi_fat_valid_cluster(fs, cluster)) {
			return GTA4L_WIFI_FORMAT;
		}
		while (cluster_left != 0u) {
			uint32_t chunk = cluster_left;
			uint64_t offset;

			if (chunk > sizeof(buffer)) {
				chunk = sizeof(buffer);
			}
			offset = (uint64_t)(fs->data_start_sector +
			    (cluster - 2u) * fs->sectors_per_cluster) *
			    GTA4L_WIFI_SECTOR_BYTES + in_cluster;
			status = wifi_fat_read(fs, offset, buffer, chunk);
			if (status != GTA4L_WIFI_OK) {
				return status;
			}
			gta4l_wifi_sha256_update(&hash, buffer, chunk);
			if (destination != NULL) {
				memcpy(destination + written, buffer, chunk);
			}
			written += chunk;
			in_cluster += chunk;
			cluster_left -= chunk;
			remaining -= chunk;
		}
		if (remaining != 0u) {
			uint32_t next;

			status = wifi_fat_next(fs, cluster, &next);
			if (status != GTA4L_WIFI_OK) {
				return status;
			}
			if (next == 0u) {
				return GTA4L_WIFI_BOUNDS;
			}
			cluster = next;
			steps++;
			if (steps > fs->cluster_count) {
				return GTA4L_WIFI_FORMAT;
			}
		}
	}
	gta4l_wifi_sha256_final(&hash, digest);
	for (i = 0u; i < sizeof(digest); i++) {
		difference |= (uint8_t)(digest[i] ^ pin->sha256[i]);
	}
	if (difference != 0u) {
		if (destination != NULL) {
			memset(destination, 0, pin->bytes);
		}
		return GTA4L_WIFI_MISMATCH;
	}
	if (bytes_out != NULL) {
		*bytes_out = file.bytes;
	}
	return GTA4L_WIFI_OK;
}

/* ---- W2 MDT ELF32 parser ---------------------------------------------- */
int
gta4l_wifi_mdt_parse(const uint8_t *data, size_t length,
    struct gta4l_wifi_mdt_image *image)
{
	uint32_t phoff;
	uint16_t phentsize;
	uint16_t phnum;
	uint32_t phdr0_filesz;
	uint32_t hash_index = 0u;
	uint32_t hash_size;
	uint32_t metadata_bytes;
	uint32_t i;

	if (data == NULL || image == NULL || length < 52u) {
		return GTA4L_WIFI_FORMAT;
	}
	memset(image, 0, sizeof(*image));
	if (data[0] != 0x7fu || data[1] != 'E' || data[2] != 'L' ||
	    data[3] != 'F' || data[4] != 1u || data[5] != 1u) {
		return GTA4L_WIFI_FORMAT;
	}
	phoff = wifi_get32(data + 28);
	phentsize = wifi_get16(data + 42);
	phnum = wifi_get16(data + 44);
	if (phentsize != 32u || phnum < 2u ||
	    phnum > GTA4L_WIFI_MDT_MAX_SEGMENTS ||
	    (uint64_t)phoff + (uint64_t)phnum * 32u > length) {
		return GTA4L_WIFI_FORMAT;
	}
	if (wifi_get32(data + phoff) == 1u) {
		return GTA4L_WIFI_FORMAT;
	}
	phdr0_filesz = wifi_get32(data + phoff + 16u);
	if (phdr0_filesz < (uint32_t)phoff + (uint32_t)phnum * 32u ||
	    phdr0_filesz > length) {
		return GTA4L_WIFI_FORMAT;
	}
	for (i = 1u; i < phnum; i++) {
		const uint8_t *phdr = data + phoff + i * 32u;

		if ((wifi_get32(phdr + 24u) &
		    GTA4L_WIFI_MDT_TYPE_MASK) == GTA4L_WIFI_MDT_TYPE_HASH) {
			hash_index = i;
			break;
		}
	}
	if (hash_index == 0u) {
		return GTA4L_WIFI_FORMAT;
	}
	hash_size = wifi_get32(data + phoff + hash_index * 32u + 16u);
	if (hash_size == 0u || hash_size > UINT32_MAX - phdr0_filesz) {
		return GTA4L_WIFI_FORMAT;
	}
	metadata_bytes = phdr0_filesz + hash_size;
	if (metadata_bytes > length) {
		return GTA4L_WIFI_BOUNDS;
	}
	image->hash_segment = hash_index;
	image->metadata_bytes = metadata_bytes;
	image->phdr_count = phnum;
	image->min_paddr = UINT32_MAX;
	for (i = 0u; i < phnum; i++) {
		const uint8_t *phdr = data + phoff + i * 32u;
		uint32_t type = wifi_get32(phdr);
		uint32_t paddr = wifi_get32(phdr + 12u);
		uint32_t filesz = wifi_get32(phdr + 16u);
		uint32_t memsz = wifi_get32(phdr + 20u);
		uint32_t flags = wifi_get32(phdr + 24u);
		uint64_t end;
		uint64_t aligned;
		struct gta4l_wifi_mdt_segment *segment;

		if (type != 1u ||
		    (flags & GTA4L_WIFI_MDT_TYPE_MASK) ==
		    GTA4L_WIFI_MDT_TYPE_HASH || memsz == 0u) {
			continue;
		}
		if (filesz > memsz ||
		    image->segment_count >= GTA4L_WIFI_MDT_MAX_SEGMENTS) {
			return GTA4L_WIFI_FORMAT;
		}
		end = (uint64_t)paddr + memsz;
		aligned = (end + 4095u) & ~(uint64_t)4095u;
		if (aligned > UINT32_MAX) {
			return GTA4L_WIFI_FORMAT;
		}
		if ((flags & GTA4L_WIFI_MDT_RELOCATABLE) != 0u) {
			image->relocatable = 1u;
		}
		if (paddr < image->min_paddr) {
			image->min_paddr = paddr;
		}
		if (aligned > image->max_paddr) {
			image->max_paddr = (uint32_t)aligned;
		}
		segment = &image->segments[image->segment_count++];
		segment->index = i;
		segment->paddr = paddr;
		segment->filesz = filesz;
		segment->memsz = memsz;
		segment->flags = flags;
	}
	if (image->segment_count == 0u ||
	    image->min_paddr >= image->max_paddr) {
		return GTA4L_WIFI_FORMAT;
	}
	image->span = image->max_paddr - image->min_paddr;
	if (image->span == 0u) {
		return GTA4L_WIFI_FORMAT;
	}
	return GTA4L_WIFI_OK;
}

int
gta4l_wifi_mdt_segment_place(const struct gta4l_wifi_mdt_image *image,
    uint32_t index, uint64_t mem_phys, uint64_t mem_size, uint64_t *offset)
{
	uint64_t base;
	uint64_t at;
	uint32_t i;

	if (image == NULL || offset == NULL || mem_size == 0u ||
	    image->segment_count == 0u ||
	    image->segment_count > GTA4L_WIFI_MDT_MAX_SEGMENTS) {
		return GTA4L_WIFI_FORMAT;
	}
	base = image->relocatable != 0u ? image->min_paddr : mem_phys;
	for (i = 0u; i < image->segment_count; i++) {
		const struct gta4l_wifi_mdt_segment *segment =
		    &image->segments[i];

		if (segment->index != index) {
			continue;
		}
		if (segment->paddr < base) {
			return GTA4L_WIFI_BOUNDS;
		}
		at = (uint64_t)segment->paddr - base;
		if (at > mem_size || segment->memsz > mem_size - at) {
			return GTA4L_WIFI_BOUNDS;
		}
		*offset = at;
		return GTA4L_WIFI_OK;
	}
	return GTA4L_WIFI_ABSENT;
}

/* ---- W2 RPM-GLINK intentless channel ---------------------------------- */
int
gta4l_wifi_rpm_toc_parse(const uint8_t toc[GTA4L_WIFI_RPM_TOC_SIZE],
    struct gta4l_wifi_rpm_toc *out)
{
	uint32_t count;
	uint32_t i;
	int have_tx = 0;
	int have_rx = 0;

	if (toc == NULL || out == NULL) {
		return GTA4L_WIFI_FORMAT;
	}
	memset(out, 0, sizeof(*out));
	if (wifi_get32(toc) != GTA4L_WIFI_RPM_TOC_MAGIC) {
		return GTA4L_WIFI_UNSUPPORTED;
	}
	count = wifi_get32(toc + 4u);
	if (count > (GTA4L_WIFI_RPM_TOC_SIZE - 8u) / 12u) {
		return GTA4L_WIFI_FORMAT;
	}
	for (i = 0u; i < count; i++) {
		const uint8_t *entry = toc + 8u + i * 12u;
		uint32_t id = wifi_get32(entry);
		uint32_t offset = wifi_get32(entry + 4u);
		uint32_t size = wifi_get32(entry + 8u);

		if (id != GTA4L_WIFI_RPM_TX_FIFO_ID &&
		    id != GTA4L_WIFI_RPM_RX_FIFO_ID) {
			continue;
		}
		if ((offset & 3u) != 0u || size < 16u || (size & 3u) != 0u ||
		    (uint64_t)offset + 8u + size >
		    GTA4L_WIFI_RPM_MSG_RAM_SIZE) {
			return GTA4L_WIFI_FORMAT;
		}
		if (id == GTA4L_WIFI_RPM_TX_FIFO_ID) {
			if (have_tx) {
				return GTA4L_WIFI_FORMAT;
			}
			out->tx_offset = offset;
			out->tx_length = size;
			have_tx = 1;
		} else {
			if (have_rx) {
				return GTA4L_WIFI_FORMAT;
			}
			out->rx_offset = offset;
			out->rx_length = size;
			have_rx = 1;
		}
	}
	return (have_tx && have_rx) ? GTA4L_WIFI_OK :
	    GTA4L_WIFI_ABSENT;
}

static uint32_t
wifi_rpm_read32(const struct gta4l_wifi_rpm_glink *glink, uint32_t offset)
{
	return glink->io->read32(glink->io->context, offset);
}

static void
wifi_rpm_write32(const struct gta4l_wifi_rpm_glink *glink, uint32_t offset,
    uint32_t value)
{
	glink->io->write32(glink->io->context, offset, value);
}

static void
wifi_rpm_kick(struct gta4l_wifi_rpm_glink *glink)
{
	glink->kick_count++;
	if (glink->io != NULL && glink->io->kick != NULL) {
		glink->io->kick(glink->io->context);
	}
}

static int
wifi_rpm_tx_raw(struct gta4l_wifi_rpm_glink *glink, const uint8_t *header,
    size_t header_length, const uint8_t *data, size_t data_length)
{
	uint8_t frame[GTA4L_WIFI_RPM_GLINK_MAX_PACKET + 32u];
	uint32_t tail;
	uint32_t head;
	uint32_t available;
	uint32_t length;
	uint32_t total;
	uint32_t wire;
	uint32_t i;

	if (glink == NULL || glink->io == NULL ||
	    glink->io->read32 == NULL || glink->io->write32 == NULL ||
	    header == NULL || (data == NULL && data_length != 0u) ||
	    header_length == 0u || (header_length & 3u) != 0u) {
		return GTA4L_WIFI_FORMAT;
	}
	total = (uint32_t)header_length + (uint32_t)data_length;
	wire = (total + 7u) & ~7u;
	if (total >= glink->toc.tx_length ||
	    wire > sizeof(frame)) {
		glink->tx_error = 1u;
		glink->error_count++;
		return GTA4L_WIFI_BOUNDS;
	}
	tail = wifi_rpm_read32(glink, glink->toc.tx_offset);
	head = wifi_rpm_read32(glink, glink->toc.tx_offset + 4u);
	length = glink->toc.tx_length;
	if (tail >= length || head >= length) {
		glink->tx_error = 1u;
		glink->error_count++;
		return GTA4L_WIFI_FORMAT;
	}
	available = (tail <= head) ? (length - head + tail) : (tail - head);
	if (available < wire) {
		return GTA4L_WIFI_IO;
	}
	memset(frame, 0, wire);
	memcpy(frame, header, header_length);
	if (data_length != 0u) {
		memcpy(frame + header_length, data, data_length);
	}
	for (i = 0u; i < wire; i += 4u) {
		uint32_t word = wifi_get32(frame + i);
		uint32_t at = head + i;

		if (at >= length) {
			at -= length;
		}
		if ((at & 3u) != 0u) {
			glink->tx_error = 1u;
			glink->error_count++;
			return GTA4L_WIFI_FORMAT;
		}
		wifi_rpm_write32(glink, glink->toc.tx_offset + 8u + at,
		    word);
	}
	head += wire;
	if (head >= length) {
		head -= length;
	}
	wifi_rpm_write32(glink, glink->toc.tx_offset + 4u, head);
	wifi_rpm_kick(glink);
	return GTA4L_WIFI_OK;
}

static int
wifi_rpm_tx_simple(struct gta4l_wifi_rpm_glink *glink, uint16_t command,
    uint16_t param1, uint32_t param2)
{
	uint8_t header[GTA4L_WIFI_GLINK_HEADER_SIZE];

	wifi_put16(header, command);
	wifi_put16(header + 2u, param1);
	wifi_put32(header + 4u, param2);
	return wifi_rpm_tx_raw(glink, header, sizeof(header), NULL, 0u);
}

static int
wifi_rpm_rx_avail(struct gta4l_wifi_rpm_glink *glink, uint32_t *available)
{
	uint32_t tail = wifi_rpm_read32(glink, glink->toc.rx_offset);
	uint32_t head = wifi_rpm_read32(glink, glink->toc.rx_offset + 4u);
	uint32_t length = glink->toc.rx_length;

	if (tail >= length || head >= length) {
		glink->rx_error = 1u;
		glink->error_count++;
		return GTA4L_WIFI_FORMAT;
	}
	*available = (head >= tail) ? (head - tail) :
	    (length - tail + head);
	return GTA4L_WIFI_OK;
}

static int
wifi_rpm_rx_read(struct gta4l_wifi_rpm_glink *glink, uint32_t offset,
    void *destination, uint32_t bytes)
{
	uint8_t *out = destination;
	uint32_t tail = wifi_rpm_read32(glink, glink->toc.rx_offset);
	uint32_t length = glink->toc.rx_length;
	uint32_t i;

	if (tail >= length || (destination == NULL && bytes != 0u)) {
		return GTA4L_WIFI_FORMAT;
	}
	for (i = 0u; i < bytes; i++) {
		uint32_t position = tail + offset + i;
		uint32_t word;

		while (position >= length) {
			position -= length;
		}
		word = wifi_rpm_read32(glink,
		    glink->toc.rx_offset + 8u + (position & ~3u));
		out[i] = (uint8_t)(word >> (8u * (position & 3u)));
	}
	return GTA4L_WIFI_OK;
}

static void
wifi_rpm_rx_advance(struct gta4l_wifi_rpm_glink *glink, uint32_t count)
{
	uint32_t tail = wifi_rpm_read32(glink, glink->toc.rx_offset);
	uint32_t length = glink->toc.rx_length;

	tail += count;
	while (tail >= length) {
		tail -= length;
	}
	wifi_rpm_write32(glink, glink->toc.rx_offset, tail);
}

static void
wifi_rpm_receive_version(struct gta4l_wifi_rpm_glink *glink,
    uint32_t version, uint32_t features)
{
	if (version == 0u) {
		return;
	}
	if (version == GTA4L_WIFI_GLINK_VERSION) {
		glink->features &= features;
		glink->remote_version_seen = 1u;
	}
	(void)wifi_rpm_tx_simple(glink, GTA4L_WIFI_GLINK_CMD_VERSION_ACK,
	    GTA4L_WIFI_GLINK_VERSION, glink->features);
}

static void
wifi_rpm_receive_version_ack(struct gta4l_wifi_rpm_glink *glink,
    uint32_t version, uint32_t features)
{
	if (version == 0u) {
		glink->error_count++;
		return;
	}
	if (version == GTA4L_WIFI_GLINK_VERSION) {
		glink->remote_version_seen = 1u;
		if (features != glink->features) {
			glink->features &= features;
			(void)wifi_rpm_tx_simple(glink,
			    GTA4L_WIFI_GLINK_CMD_VERSION,
			    GTA4L_WIFI_GLINK_VERSION,
			    glink->features);
		} else {
			glink->version_acked = 1u;
		}
		return;
	}
	(void)wifi_rpm_tx_simple(glink, GTA4L_WIFI_GLINK_CMD_VERSION,
	    GTA4L_WIFI_GLINK_VERSION, glink->features);
}

int
gta4l_wifi_rpm_glink_init(struct gta4l_wifi_rpm_glink *glink,
    const struct gta4l_wifi_rpm_io *io,
    const struct gta4l_wifi_rpm_toc *toc)
{
	if (glink == NULL || io == NULL || io->read32 == NULL ||
	    io->write32 == NULL || toc == NULL ||
	    toc->tx_length < 16u || toc->rx_length < 16u ||
	    (toc->tx_length & 3u) != 0u ||
	    (toc->rx_length & 3u) != 0u ||
	    (uint64_t)toc->tx_offset + 8u + toc->tx_length >
	    GTA4L_WIFI_RPM_MSG_RAM_SIZE ||
	    (uint64_t)toc->rx_offset + 8u + toc->rx_length >
	    GTA4L_WIFI_RPM_MSG_RAM_SIZE) {
		return GTA4L_WIFI_FORMAT;
	}
	memset(glink, 0, sizeof(*glink));
	glink->io = io;
	glink->toc = *toc;
	glink->features = 0u;
	glink->lcid = 0u;
	glink->rcid = 0u;
	wifi_rpm_write32(glink, toc->tx_offset + 4u, 0u);
	wifi_rpm_write32(glink, toc->rx_offset, 0u);
	return GTA4L_WIFI_OK;
}

int
gta4l_wifi_rpm_glink_start(struct gta4l_wifi_rpm_glink *glink)
{
	int status;

	if (glink == NULL || glink->io == NULL) {
		return GTA4L_WIFI_FORMAT;
	}
	if (glink->version_sent != 0u) {
		return GTA4L_WIFI_OK;
	}
	status = wifi_rpm_tx_simple(glink, GTA4L_WIFI_GLINK_CMD_VERSION,
	    GTA4L_WIFI_GLINK_VERSION, glink->features);
	if (status == GTA4L_WIFI_OK) {
		glink->version_sent = 1u;
	}
	return status;
}

int
gta4l_wifi_rpm_glink_open(struct gta4l_wifi_rpm_glink *glink,
    uint16_t lcid, const char *name)
{
	uint8_t request[GTA4L_WIFI_GLINK_HEADER_SIZE + 64u];
	size_t name_length;
	size_t send_length;
	int status;

	if (glink == NULL || glink->io == NULL || name == NULL ||
	    lcid == 0u) {
		return GTA4L_WIFI_FORMAT;
	}
	name_length = strlen(name) + 1u;
	if (name_length > 64u) {
		return GTA4L_WIFI_FORMAT;
	}
	send_length = (GTA4L_WIFI_GLINK_HEADER_SIZE + name_length + 7u) &
	    ~(size_t)7u;
	memset(request, 0, sizeof(request));
	wifi_put16(request, GTA4L_WIFI_GLINK_CMD_OPEN);
	wifi_put16(request + 2u, lcid);
	wifi_put32(request + 4u, (uint32_t)name_length);
	memcpy(request + GTA4L_WIFI_GLINK_HEADER_SIZE, name, name_length);
	status = wifi_rpm_tx_raw(glink, request, send_length, NULL, 0u);
	if (status == GTA4L_WIFI_OK) {
		glink->lcid = lcid;
		glink->open_sent = 1u;
	}
	return status;
}

int
gta4l_wifi_rpm_glink_send(struct gta4l_wifi_rpm_glink *glink,
    const uint8_t *data, size_t length)
{
	uint8_t header[16];
	int status;

	if (glink == NULL || glink->io == NULL || data == NULL ||
	    length == 0u || length > GTA4L_WIFI_RPM_MAX_PACKET ||
	    glink->channel_up == 0u) {
		return GTA4L_WIFI_FORMAT;
	}
	wifi_put16(header, GTA4L_WIFI_GLINK_CMD_TX_DATA);
	wifi_put16(header + 2u, glink->lcid);
	wifi_put32(header + 4u, 0u);
	wifi_put32(header + 8u, (uint32_t)length);
	wifi_put32(header + 12u, 0u);
	status = wifi_rpm_tx_raw(glink, header, sizeof(header), data,
	    length);
	if (status == GTA4L_WIFI_OK) {
		glink->tx_packets++;
	}
	return status;
}

int
gta4l_wifi_rpm_glink_poll(struct gta4l_wifi_rpm_glink *glink)
{
	unsigned int guard;

	if (glink == NULL || glink->io == NULL ||
	    glink->io->read32 == NULL || glink->io->write32 == NULL) {
		return GTA4L_WIFI_FORMAT;
	}
	if (glink->rx_error != 0u || glink->tx_error != 0u) {
		return GTA4L_WIFI_FORMAT;
	}
	for (guard = 0u; guard < 256u; guard++) {
		uint8_t header[GTA4L_WIFI_GLINK_HEADER_SIZE];
		uint32_t available = 0u;
		uint32_t command;
		uint32_t param1;
		uint32_t param2;
		uint32_t consume = 0u;
		int status = wifi_rpm_rx_avail(glink, &available);

		if (status != GTA4L_WIFI_OK) {
			return status;
		}
		if (available < GTA4L_WIFI_GLINK_HEADER_SIZE) {
			break;
		}
		status = wifi_rpm_rx_read(glink, 0u, header, sizeof(header));
		if (status != GTA4L_WIFI_OK) {
			return status;
		}
		command = wifi_get16(header);
		param1 = wifi_get16(header + 2u);
		param2 = wifi_get32(header + 4u);
		switch (command) {
		case GTA4L_WIFI_GLINK_CMD_VERSION:
			consume = 8u;
			if (available < consume) {
				break;
			}
			wifi_rpm_receive_version(glink, param1, param2);
			break;
		case GTA4L_WIFI_GLINK_CMD_VERSION_ACK:
			consume = 8u;
			if (available < consume) {
				break;
			}
			wifi_rpm_receive_version_ack(glink, param1, param2);
			break;
		case GTA4L_WIFI_GLINK_CMD_OPEN: {
			uint8_t name[65];
			uint32_t aligned;
			size_t j;

			if (param2 == 0u || param2 > 64u) {
				glink->rx_error = 1u;
				glink->error_count++;
				return GTA4L_WIFI_FORMAT;
			}
			aligned = (param2 + 7u) & ~7u;
			consume = 8u + aligned;
			if (available < consume) {
				break;
			}
			memset(name, 0, sizeof(name));
			status = wifi_rpm_rx_read(glink, 8u, name, param2);
			if (status != GTA4L_WIFI_OK) {
				return status;
			}
			name[64] = '\0';
			for (j = 0u; j < param2; j++) {
				if (name[j] == '\0') {
					break;
				}
			}
			if (j == param2) {
				name[param2 < 64u ? param2 : 64u] = '\0';
			}
			if (wifi_name_equal((const char *)name,
			    "rpm_requests")) {
				glink->rcid = (uint16_t)param1;
				glink->remote_open_received = 1u;
				status = wifi_rpm_tx_simple(glink,
				    GTA4L_WIFI_GLINK_CMD_OPEN_ACK,
				    glink->rcid, 0u);
				if (status != GTA4L_WIFI_OK) {
					return status;
				}
			}
			break;
		}
		case GTA4L_WIFI_GLINK_CMD_OPEN_ACK:
			consume = 8u;
			if (available < consume) {
				break;
			}
			if (glink->open_sent != 0u &&
			    param1 == glink->lcid) {
				glink->open_ack_received = 1u;
			}
			break;
		case GTA4L_WIFI_GLINK_CMD_TX_DATA:
		case GTA4L_WIFI_GLINK_CMD_TX_DATA_CONT: {
			uint8_t data_header[16];
			uint32_t chunk;
			uint32_t left;

			consume = 16u;
			if (available < consume) {
				break;
			}
			status = wifi_rpm_rx_read(glink, 0u, data_header,
			    sizeof(data_header));
			if (status != GTA4L_WIFI_OK) {
				return status;
			}
			chunk = wifi_get32(data_header + 8u);
			left = wifi_get32(data_header + 12u);
			if (chunk > GTA4L_WIFI_RPM_GLINK_RX_MAX ||
			    left > GTA4L_WIFI_RPM_GLINK_RX_MAX ||
			    chunk + left > GTA4L_WIFI_RPM_GLINK_RX_MAX) {
				glink->rx_error = 1u;
				glink->error_count++;
				return GTA4L_WIFI_BOUNDS;
			}
			consume = (16u + chunk + 7u) & ~7u;
			if (available < consume) {
				break;
			}
			if (glink->rx_active == 0u) {
				if (command != GTA4L_WIFI_GLINK_CMD_TX_DATA ||
				    chunk == 0u) {
					glink->rx_error = 1u;
					glink->error_count++;
					return GTA4L_WIFI_FORMAT;
				}
				glink->rx_total = chunk + left;
				glink->rx_received = 0u;
				glink->rx_active = 1u;
			}
			if (glink->rx_received + chunk >
			    glink->rx_total) {
				glink->rx_error = 1u;
				glink->error_count++;
				return GTA4L_WIFI_FORMAT;
			}
			if (glink->rcid != 0u &&
			    param1 == glink->rcid) {
				status = wifi_rpm_rx_read(glink, 16u,
				    glink->rx_packet +
				    glink->rx_received, chunk);
				if (status != GTA4L_WIFI_OK) {
					return status;
				}
			}
			glink->rx_received += chunk;
			if (glink->rx_total - glink->rx_received !=
			    left) {
				glink->rx_error = 1u;
				glink->error_count++;
				return GTA4L_WIFI_FORMAT;
			}
			if (left == 0u) {
				if (glink->rcid != 0u &&
				    param1 == glink->rcid) {
					if (glink->data_cb != NULL) {
						glink->data_cb(
						    glink->data_context,
						    glink->rx_packet,
						    glink->rx_total);
					}
					glink->rx_packets++;
				}
				glink->rx_active = 0u;
				glink->rx_total = 0u;
				glink->rx_received = 0u;
			}
			break;
		}
		case GTA4L_WIFI_GLINK_CMD_READ_NOTIF:
			consume = 8u;
			if (available < consume) {
				break;
			}
			wifi_rpm_kick(glink);
			break;
		case GTA4L_WIFI_GLINK_CMD_INTENT: {
			uint32_t aligned;

			if (param2 > 64u) {
				glink->rx_error = 1u;
				glink->error_count++;
				return GTA4L_WIFI_FORMAT;
			}
			aligned = (8u + param2 * 8u + 7u) & ~7u;
			consume = aligned;
			if (available < consume) {
				break;
			}
			break;
		}
		case GTA4L_WIFI_GLINK_CMD_RX_DONE:
		case GTA4L_WIFI_GLINK_CMD_RX_DONE_W_REUSE:
		case GTA4L_WIFI_GLINK_CMD_RX_INTENT_REQ_ACK:
		case GTA4L_WIFI_GLINK_CMD_SIGNALS:
			consume = 8u;
			if (available < consume) {
				break;
			}
			break;
		case GTA4L_WIFI_GLINK_CMD_CLOSE:
			consume = 8u;
			if (available < consume) {
				break;
			}
			if (glink->rcid != 0u &&
			    param1 == glink->rcid) {
				(void)wifi_rpm_tx_simple(glink,
				    GTA4L_WIFI_GLINK_CMD_CLOSE_ACK,
				    glink->rcid, 0u);
				glink->channel_closed = 1u;
			}
			break;
		case GTA4L_WIFI_GLINK_CMD_CLOSE_ACK:
			consume = 8u;
			if (available < consume) {
				break;
			}
			if (param1 == glink->lcid) {
				glink->channel_closed = 1u;
			}
			break;
		default:
			glink->rx_error = 1u;
			glink->error_count++;
			return GTA4L_WIFI_UNSUPPORTED;
		}
		if (consume == 0u) {
			break;
		}
		if (available < consume) {
			break;
		}
		wifi_rpm_rx_advance(glink, consume);
		glink->rx_commands++;
		glink->channel_up =
		    (glink->version_acked != 0u &&
		    glink->open_sent != 0u &&
		    glink->open_ack_received != 0u &&
		    glink->remote_open_received != 0u &&
		    glink->channel_closed == 0u) ? 1u : 0u;
	}
	return GTA4L_WIFI_OK;
}

int
gta4l_wifi_rpm_parse_response(const uint8_t *data, size_t length,
    struct gta4l_wifi_rpm_response *response)
{
	uint32_t header_length;
	size_t offset;
	size_t end;

	if (data == NULL || response == NULL || length < 16u) {
		return GTA4L_WIFI_FORMAT;
	}
	memset(response, 0, sizeof(*response));
	if (wifi_get32(data) != GTA4L_WIFI_RPM_SERVICE_REQUEST) {
		return GTA4L_WIFI_FORMAT;
	}
	header_length = wifi_get32(data + 4u);
	if (header_length > length - 8u ||
	    header_length < 8u) {
		return GTA4L_WIFI_FORMAT;
	}
	response->header_length = header_length;
	end = 8u + header_length;
	offset = 8u;
	while (offset < end) {
		uint32_t message_type;
		uint32_t message_length;
		size_t next;

		if (end - offset < 8u) {
			return GTA4L_WIFI_FORMAT;
		}
		message_type = wifi_get32(data + offset);
		message_length = wifi_get32(data + offset + 4u);
		if ((uint64_t)offset + 8u + message_length > end) {
			return GTA4L_WIFI_FORMAT;
		}
		response->messages++;
		if (message_type == GTA4L_WIFI_RPM_MSG_TYPE_MSG_ID) {
			response->success++;
		} else if (message_type ==
		    GTA4L_WIFI_RPM_MSG_TYPE_ERR) {
			const uint8_t *payload = data + offset + 8u;
			static const char absent_text[] =
			    "resource does not exist";
			size_t text_length = sizeof(absent_text) - 1u;
			size_t i;
			int absent = 0;

			if (message_length >= text_length) {
				for (i = 0u;
				    i + text_length <= message_length;
				    i++) {
					if (memcmp(payload + i, absent_text,
					    text_length) == 0) {
						absent = 1;
						break;
					}
				}
			}
			if (absent) {
				response->absent++;
			} else {
				response->remote_errors++;
			}
		} else {
			response->unknown++;
		}
		next = (offset + 8u + message_length + 3u) & ~(size_t)3u;
		if (next <= offset) {
			return GTA4L_WIFI_FORMAT;
		}
		offset = next;
	}
	return response->messages != 0u ? GTA4L_WIFI_OK :
	    GTA4L_WIFI_FORMAT;
}

/* ---- W2 PAS call encoders and SMEM / SMP2P helpers --------------------- */
void
gta4l_wifi_scm_pas_init_image(uint32_t pas_id, uint64_t metadata_pa,
    struct gta4l_wifi_scm_call *call)
{
	if (call == NULL) {
		return;
	}
	memset(call, 0, sizeof(*call));
	call->function = gta4l_wifi_scm_function(GTA4L_WIFI_SCM_OWNER_SIP,
	    GTA4L_WIFI_SCM_SVC_PIL, GTA4L_WIFI_SCM_PAS_INIT_IMAGE, 0);
	call->arginfo = 0x82u;
	call->args[0] = pas_id;
	call->args[1] = metadata_pa;
}

void
gta4l_wifi_scm_pas_mem_setup(uint32_t pas_id, uint64_t addr,
    uint64_t size, struct gta4l_wifi_scm_call *call)
{
	if (call == NULL) {
		return;
	}
	memset(call, 0, sizeof(*call));
	call->function = gta4l_wifi_scm_function(GTA4L_WIFI_SCM_OWNER_SIP,
	    GTA4L_WIFI_SCM_SVC_PIL, GTA4L_WIFI_SCM_PAS_MEM_SETUP, 0);
	call->arginfo = 3u;
	call->args[0] = pas_id;
	call->args[1] = addr;
	call->args[2] = size;
}

void
gta4l_wifi_scm_pas_auth_and_reset(uint32_t pas_id,
    struct gta4l_wifi_scm_call *call)
{
	if (call == NULL) {
		return;
	}
	memset(call, 0, sizeof(*call));
	call->function = gta4l_wifi_scm_function(GTA4L_WIFI_SCM_OWNER_SIP,
	    GTA4L_WIFI_SCM_SVC_PIL, GTA4L_WIFI_SCM_PAS_AUTH_AND_RESET, 0);
	call->arginfo = 1u;
	call->args[0] = pas_id;
}

int
gta4l_wifi_scm_call_ok(int64_t status, uint64_t result)
{
	return status == 0 && result == 0u;
}

static int
wifi_smem_validate_partition(const struct gta4l_wifi_smem_reader *reader,
    const struct gta4l_wifi_smem_partition *partition)
{
	if (partition->cacheline < 4u || partition->cacheline > 4096u ||
	    (partition->cacheline & (partition->cacheline - 1u)) != 0u ||
	    partition->uncached < 32u ||
	    partition->uncached > partition->cached ||
	    partition->cached > partition->bytes ||
	    !wifi_span(reader->bytes, partition->offset,
	    partition->bytes)) {
		return GTA4L_WIFI_FORMAT;
	}
	return GTA4L_WIFI_OK;
}

static int
wifi_smem_write_check(const struct gta4l_wifi_smem_reader *reader,
    const struct gta4l_wifi_smem_write_io *writer, uint32_t offset,
    const void *source, uint32_t bytes)
{
	if (!wifi_span(reader->bytes, offset, bytes) ||
	    (source == NULL && bytes != 0u)) {
		return GTA4L_WIFI_BOUNDS;
	}
	if (writer->write(writer->context, offset, source, bytes) != 0) {
		return GTA4L_WIFI_IO;
	}
	return GTA4L_WIFI_OK;
}

int
gta4l_wifi_smem_alloc_uncached(const struct gta4l_wifi_smem_reader *reader,
    const struct gta4l_wifi_smem_write_io *writer,
    const struct gta4l_wifi_smem_layout *layout, uint16_t host0,
    uint16_t host1, uint16_t item, const uint8_t *payload, uint32_t bytes,
    struct gta4l_wifi_smem_item *allocated)
{
	const struct gta4l_wifi_smem_partition *partition;
	struct gta4l_wifi_smem_item existing;
	uint8_t header[16];
	uint8_t zeros[64];
	uint8_t word[4];
	uint32_t offset;
	uint32_t aligned;
	uint32_t need;
	uint32_t written;
	uint32_t sample;
	int status;

	if (reader == NULL || writer == NULL || writer->write == NULL ||
	    layout == NULL || allocated == NULL ||
	    (payload == NULL && bytes != 0u) || item < 8u) {
		return GTA4L_WIFI_FORMAT;
	}
	memset(allocated, 0, sizeof(*allocated));
	status = wifi_smem_select_partition(layout, host0, host1,
	    &partition);
	if (status != GTA4L_WIFI_OK) {
		return status;
	}
	status = wifi_smem_validate_partition(reader, partition);
	if (status != GTA4L_WIFI_OK) {
		return status;
	}
	/* Walk the uncached list and verify it ends at the free boundary. */
	for (offset = 32u; offset < partition->uncached;) {
		uint32_t entry_bytes;
		uint16_t pad;
		uint16_t gap;

		if (!wifi_span(partition->uncached, offset, sizeof(header))) {
			return GTA4L_WIFI_FORMAT;
		}
		status = wifi_smem_read(reader, partition->offset + offset,
		    header, sizeof(header));
		if (status != GTA4L_WIFI_OK) {
			return status;
		}
		entry_bytes = wifi_get32(header + 4u);
		pad = wifi_get16(header + 8u);
		gap = wifi_get16(header + 10u);
		if (wifi_get16(header) != 0xa5a5u || pad > entry_bytes ||
		    entry_bytes > UINT32_MAX - offset ||
		    !wifi_span(partition->uncached, offset + 16u, gap) ||
		    !wifi_span(partition->uncached, offset + 16u + gap,
		    entry_bytes)) {
			return GTA4L_WIFI_FORMAT;
		}
		if (wifi_get16(header + 2u) == item) {
			if (wifi_get16(header + 2u) != 0u) {
				uint32_t payload_offset = partition->offset +
				    offset + 16u + gap;
				uint32_t item_bytes = entry_bytes - pad;
				uint32_t zero_bytes =
				    (item_bytes + 7u) & ~7u;

				if (item_bytes < bytes) {
					return GTA4L_WIFI_MISMATCH;
				}
				memset(zeros, 0, sizeof(zeros));
				for (written = 0u; written < zero_bytes;) {
					uint32_t chunk = zero_bytes - written;

					if (chunk > sizeof(zeros)) {
						chunk = sizeof(zeros);
					}
					status = wifi_smem_write_check(
					    reader, writer, payload_offset +
					    written, zeros, chunk);
					if (status != GTA4L_WIFI_OK) {
						return status;
					}
					written += chunk;
				}
				if (bytes != 0u) {
					status = wifi_smem_write_check(
					    reader, writer, payload_offset,
					    payload, bytes);
					if (status != GTA4L_WIFI_OK) {
						return status;
					}
				}
				allocated->offset = payload_offset;
				allocated->bytes = bytes;
				return GTA4L_WIFI_OK;
			}
		}
		offset += 16u + gap + entry_bytes;
	}
	if (offset != partition->uncached) {
		return GTA4L_WIFI_FORMAT;
	}
	status = gta4l_wifi_smem_find_item(reader, layout, host0, host1,
	    item, &existing);
	if (status == GTA4L_WIFI_OK) {
		return GTA4L_WIFI_MISMATCH;
	}
	if (status != GTA4L_WIFI_ABSENT) {
		return status;
	}
	if (bytes > UINT32_MAX - 7u) {
		return GTA4L_WIFI_BOUNDS;
	}
	aligned = (bytes + 7u) & ~7u;
	if (aligned > UINT32_MAX - 16u) {
		return GTA4L_WIFI_BOUNDS;
	}
	need = 16u + aligned;
	if (offset > partition->cached ||
	    need > partition->cached - offset ||
	    !wifi_span(partition->bytes, offset, need)) {
		return GTA4L_WIFI_BOUNDS;
	}
	memset(header, 0, sizeof(header));
	wifi_put16(header, 0xa5a5u);
	wifi_put16(header + 2u, item);
	wifi_put32(header + 4u, aligned);
	wifi_put16(header + 8u, (uint16_t)(aligned - bytes));
	wifi_put16(header + 10u, 0u);
	status = wifi_smem_write_check(reader, writer,
	    partition->offset + offset, header, sizeof(header));
	if (status != GTA4L_WIFI_OK) {
		return status;
	}
	memset(zeros, 0, sizeof(zeros));
	for (written = 0u; written < aligned;) {
		uint32_t chunk = aligned - written;

		if (chunk > sizeof(zeros)) {
			chunk = sizeof(zeros);
		}
		status = wifi_smem_write_check(reader, writer,
		    partition->offset + offset + 16u + written, zeros,
		    chunk);
		if (status != GTA4L_WIFI_OK) {
			return status;
		}
		written += chunk;
	}
	if (bytes != 0u) {
		status = wifi_smem_write_check(reader, writer,
		    partition->offset + offset + 16u, payload, bytes);
		if (status != GTA4L_WIFI_OK) {
			return status;
		}
	}
	sample = offset + need;
	wifi_put32(word, sample);
	status = wifi_smem_write_check(reader, writer,
	    partition->offset + 12u, word, sizeof(word));
	if (status != GTA4L_WIFI_OK) {
		return status;
	}
	allocated->offset = partition->offset + offset + 16u;
	allocated->bytes = bytes;
	return GTA4L_WIFI_OK;
}

size_t
gta4l_wifi_smp2p_build_outbound(uint8_t *out, size_t capacity,
    uint16_t local_pid, uint16_t remote_pid, const char *entry,
    uint8_t version, uint32_t features)
{
	size_t length;

	if (out == NULL || capacity < GTA4L_WIFI_SMP2P_ITEM_BYTES ||
	    entry == NULL || version < 1u || version > 2u ||
	    features > 0x00ffffffu) {
		return 0u;
	}
	length = strlen(entry);
	if (length == 0u || length >= 16u) {
		return 0u;
	}
	memset(out, 0, GTA4L_WIFI_SMP2P_ITEM_BYTES);
	wifi_put32(out, 0x504d5324u);
	wifi_put32(out + 4u, (uint32_t)version | (features << 8));
	wifi_put32(out + 8u, (uint32_t)local_pid |
	    ((uint32_t)remote_pid << 16));
	wifi_put32(out + 12u, GTA4L_WIFI_SMP2P_MAX_ENTRIES |
	    (1u << 16));
	wifi_put32(out + 16u, 0u);
	memcpy(out + 20u, entry, length);
	wifi_put32(out + 36u, 0u);
	return GTA4L_WIFI_SMP2P_ITEM_BYTES;
}

const struct gta4l_wifi_firmware_pin gta4l_wifi_modem_pins[] = {
	{
		.name = "modem.mdt",
		.bytes = 9100u,
		.sha256 = {
			0xb7, 0x57, 0x75, 0x2d, 0x74, 0xb2, 0xe4, 0xec,
			0x01, 0xe3, 0xc9, 0x04, 0x4b, 0x26, 0xb6, 0x97,
			0x06, 0xb1, 0x81, 0x4f, 0xe1, 0x14, 0xb0, 0x8b,
			0xa3, 0x65, 0xf7, 0xc5, 0x08, 0xbf, 0xde, 0x00
		}
	},
	{
		.name = "modem.b00",
		.bytes = 1044u,
		.sha256 = {
			0xeb, 0xb4, 0x76, 0xfa, 0x43, 0xd4, 0xa5, 0x96,
			0x53, 0xae, 0x6d, 0x70, 0xd8, 0x3a, 0xc9, 0xcd,
			0xfb, 0x18, 0x4e, 0xa9, 0x02, 0x5c, 0xd4, 0xc1,
			0xea, 0xb1, 0x1a, 0xd4, 0xf5, 0x07, 0xd3, 0xa5
		}
	},
	{
		.name = "modem.b01",
		.bytes = 8056u,
		.sha256 = {
			0xf8, 0xf9, 0x00, 0xdd, 0x22, 0x84, 0x15, 0x65,
			0xeb, 0xe9, 0xaf, 0x03, 0xd0, 0x07, 0xeb, 0x88,
			0xd9, 0x1a, 0x5c, 0x62, 0xd2, 0x18, 0xf6, 0x13,
			0x95, 0x3f, 0xd6, 0xdb, 0xea, 0x8f, 0xad, 0x97
		}
	},
	{
		.name = "modem.b02",
		.bytes = 10544u,
		.sha256 = {
			0xf2, 0x5f, 0xd3, 0xec, 0x69, 0x35, 0xab, 0xd2,
			0x0d, 0x61, 0xde, 0x99, 0x83, 0x32, 0xae, 0x12,
			0xdf, 0x48, 0x8c, 0xbc, 0x4f, 0xd6, 0x00, 0x77,
			0x26, 0x95, 0xd1, 0xd9, 0x28, 0x75, 0xe4, 0x72
		}
	},
	{
		.name = "modem.b03",
		.bytes = 8456u,
		.sha256 = {
			0x6a, 0x41, 0x36, 0x40, 0xa0, 0x1b, 0x2b, 0xff,
			0xcd, 0x53, 0x33, 0x64, 0x24, 0xcc, 0x9c, 0xf7,
			0x06, 0x9a, 0xad, 0x98, 0x24, 0x12, 0xa6, 0xa6,
			0x67, 0xb0, 0x2b, 0x5c, 0x25, 0x74, 0xde, 0xf1
		}
	},
	{
		.name = "modem.b04",
		.bytes = 302860u,
		.sha256 = {
			0x2c, 0x8d, 0x7a, 0xd2, 0xd0, 0xc3, 0x8c, 0x28,
			0x44, 0x60, 0xe7, 0x0c, 0x0b, 0xde, 0xb1, 0x1d,
			0xf4, 0x51, 0xa4, 0x2f, 0x87, 0x84, 0x3e, 0x96,
			0xd0, 0xfc, 0x26, 0x81, 0x00, 0x57, 0xed, 0x72
		}
	},
	{
		.name = "modem.b05",
		.bytes = 72120u,
		.sha256 = {
			0xa1, 0x58, 0x19, 0xbb, 0x31, 0x09, 0xc7, 0x85,
			0xb8, 0xf0, 0x14, 0xc1, 0x93, 0xad, 0x15, 0xc9,
			0x10, 0x74, 0xea, 0x20, 0x7b, 0xc5, 0x03, 0x2e,
			0x45, 0x90, 0x3d, 0x69, 0xa1, 0xa9, 0xda, 0x8e
		}
	},
	{
		.name = "modem.b06",
		.bytes = 4108u,
		.sha256 = {
			0x91, 0x06, 0x69, 0x80, 0xbd, 0xdf, 0x61, 0x6f,
			0xc7, 0x1b, 0x14, 0x31, 0x6b, 0xda, 0x9e, 0x82,
			0x03, 0x08, 0xda, 0xa2, 0x89, 0x75, 0x5f, 0x3b,
			0x97, 0x9e, 0x35, 0x4b, 0x8d, 0x7a, 0xcd, 0x03
		}
	},
	{
		.name = "modem.b07",
		.bytes = 37012u,
		.sha256 = {
			0x7d, 0x8e, 0x93, 0xed, 0x9d, 0xc2, 0xa2, 0xd5,
			0x8e, 0x0c, 0xb8, 0x1d, 0x44, 0xdc, 0x88, 0xc2,
			0x93, 0x22, 0x61, 0x62, 0x78, 0x08, 0xde, 0x34,
			0xd4, 0x61, 0xe3, 0xa9, 0xb2, 0x64, 0x7e, 0xbe
		}
	},
	{
		.name = "modem.b08",
		.bytes = 323668u,
		.sha256 = {
			0x83, 0x61, 0x29, 0x84, 0x00, 0x89, 0x61, 0x0f,
			0x98, 0xc1, 0x1f, 0x08, 0xc6, 0x9a, 0xc7, 0x32,
			0x6c, 0x4c, 0xfb, 0xbe, 0x50, 0x61, 0xfe, 0x40,
			0x91, 0x9b, 0xad, 0x4d, 0x56, 0x1d, 0x3b, 0x93
		}
	},
	{
		.name = "modem.b09",
		.bytes = 1603956u,
		.sha256 = {
			0x59, 0x10, 0x9f, 0xc3, 0xa4, 0x8f, 0xe6, 0xca,
			0x4d, 0xbb, 0x7b, 0x0b, 0x14, 0xd3, 0x71, 0x43,
			0x88, 0x79, 0xd6, 0xc6, 0xb3, 0x8d, 0x19, 0xd6,
			0x96, 0x8a, 0xe0, 0xf3, 0x18, 0xf4, 0x80, 0xfd
		}
	},
	{
		.name = "modem.b10",
		.bytes = 655360u,
		.sha256 = {
			0xc2, 0x20, 0xce, 0x05, 0xdd, 0x36, 0xbe, 0x11,
			0xdf, 0xbc, 0x02, 0x70, 0x94, 0x87, 0x5d, 0xc4,
			0x34, 0xfa, 0x8d, 0x32, 0x21, 0x13, 0xea, 0x1c,
			0xe2, 0xbd, 0x83, 0x58, 0x4e, 0x22, 0x6b, 0x9d
		}
	},
	{
		.name = "modem.b11",
		.bytes = 1344u,
		.sha256 = {
			0x03, 0x60, 0x64, 0x89, 0xc5, 0x0d, 0x80, 0xf6,
			0x02, 0x71, 0x90, 0xf2, 0x88, 0xf1, 0x68, 0x97,
			0x00, 0x12, 0xeb, 0xc4, 0x1f, 0xed, 0xff, 0xde,
			0xa5, 0x0c, 0xd7, 0xbb, 0x4f, 0xee, 0x54, 0x27
		}
	},
	{
		.name = "modem.b12",
		.bytes = 1916752u,
		.sha256 = {
			0xc9, 0xb6, 0x06, 0x64, 0x93, 0x47, 0x54, 0xb5,
			0x9c, 0x46, 0xf5, 0x7d, 0x98, 0xad, 0xbf, 0x51,
			0x77, 0x67, 0x57, 0xb8, 0x62, 0x74, 0x67, 0x0e,
			0x94, 0x76, 0x4a, 0x88, 0xe6, 0xe8, 0x93, 0x34
		}
	},
	{
		.name = "modem.b14",
		.bytes = 284u,
		.sha256 = {
			0x28, 0x7f, 0x90, 0xf8, 0xa3, 0x7b, 0x61, 0xc0,
			0x1c, 0x15, 0xf4, 0x44, 0x0a, 0xb7, 0xb9, 0x47,
			0x01, 0x91, 0x76, 0x9e, 0x5f, 0xb9, 0x21, 0xfc,
			0xb3, 0x7a, 0x2e, 0xed, 0x95, 0x84, 0x8b, 0xc7
		}
	},
	{
		.name = "modem.b15",
		.bytes = 639424u,
		.sha256 = {
			0x7d, 0xf8, 0x75, 0x53, 0xc3, 0x68, 0x73, 0x5b,
			0xd3, 0xb7, 0xa1, 0x96, 0x44, 0x26, 0xfa, 0xba,
			0xab, 0xc5, 0xab, 0x88, 0x92, 0xb9, 0x63, 0x33,
			0x5b, 0xe9, 0x92, 0x82, 0xb9, 0xc8, 0xbf, 0x0f
		}
	},
	{
		.name = "modem.b16",
		.bytes = 397584u,
		.sha256 = {
			0x1e, 0xb8, 0xec, 0xd1, 0xa7, 0xa7, 0x3f, 0x72,
			0x18, 0x7d, 0x84, 0xb2, 0x44, 0x16, 0x01, 0x20,
			0x87, 0xb8, 0x21, 0x07, 0x2c, 0x42, 0xf5, 0x29,
			0xd6, 0x84, 0xb4, 0x46, 0x22, 0xb8, 0x77, 0x66
		}
	},
	{
		.name = "modem.b17",
		.bytes = 2932665u,
		.sha256 = {
			0xe1, 0x28, 0x9f, 0xd6, 0xb2, 0x24, 0xb1, 0xda,
			0x70, 0xb8, 0xa2, 0x89, 0xa8, 0xb9, 0x38, 0x1e,
			0xbc, 0x4d, 0xc4, 0x89, 0x09, 0xe1, 0x34, 0xed,
			0xb4, 0xbb, 0x31, 0x38, 0x24, 0x68, 0xb4, 0xcc
		}
	},
	{
		.name = "modem.b18",
		.bytes = 2951468u,
		.sha256 = {
			0x4d, 0x85, 0xbc, 0xcf, 0xe0, 0x93, 0x45, 0x97,
			0x16, 0x0d, 0x62, 0xbc, 0x86, 0x98, 0xe9, 0x97,
			0xc6, 0xde, 0xdf, 0x7f, 0x1d, 0xe2, 0x2f, 0x9a,
			0xe8, 0xc4, 0xe7, 0xd2, 0x3b, 0xde, 0xf2, 0x95
		}
	},
	{
		.name = "modem.b21",
		.bytes = 82688u,
		.sha256 = {
			0x3c, 0x20, 0x65, 0x91, 0x55, 0x0f, 0xc1, 0x7c,
			0xbb, 0x56, 0x10, 0x71, 0xfc, 0xb8, 0xfe, 0x13,
			0xdb, 0xd5, 0xb1, 0x98, 0xed, 0xf6, 0xa2, 0x86,
			0xb3, 0x28, 0xc9, 0x66, 0x0e, 0xed, 0x0d, 0x34
		}
	},
	{
		.name = "modem.b22",
		.bytes = 28991552u,
		.sha256 = {
			0xc1, 0x6e, 0xc3, 0xc8, 0xae, 0x10, 0xf8, 0xb1,
			0xfe, 0x29, 0xde, 0x62, 0x83, 0xe7, 0x10, 0x3c,
			0x13, 0x67, 0x92, 0x59, 0x69, 0xda, 0x79, 0x93,
			0x95, 0xd9, 0x6a, 0x02, 0x94, 0x35, 0x1a, 0xd0
		}
	},
	{
		.name = "modem.b23",
		.bytes = 10653632u,
		.sha256 = {
			0xdc, 0x2f, 0xa9, 0x39, 0x16, 0xd1, 0x08, 0x0a,
			0x90, 0xfd, 0xcd, 0x95, 0x61, 0xa9, 0x33, 0xa6,
			0xdf, 0x8b, 0x16, 0xf5, 0x63, 0x26, 0x28, 0x3c,
			0x97, 0x30, 0xf1, 0x9d, 0xc8, 0x1c, 0x71, 0x19
		}
	},
	{
		.name = "modem.b24",
		.bytes = 568751u,
		.sha256 = {
			0x5f, 0x74, 0xa0, 0xc8, 0x41, 0x16, 0x41, 0x78,
			0x8d, 0xff, 0x15, 0x7d, 0x97, 0xae, 0xe8, 0x81,
			0x88, 0x03, 0x8a, 0x95, 0xe5, 0xea, 0x73, 0x62,
			0xf3, 0x5b, 0xb6, 0x32, 0x0a, 0x08, 0x56, 0x29
		}
	},
	{
		.name = "modem.b25",
		.bytes = 45u,
		.sha256 = {
			0xc7, 0x43, 0x8e, 0x58, 0x4f, 0x36, 0xef, 0x4a,
			0xcd, 0x33, 0xe1, 0x80, 0x63, 0x73, 0xeb, 0xee,
			0x5c, 0xf1, 0x23, 0xa0, 0x78, 0x5d, 0xaf, 0xb5,
			0xef, 0x46, 0x6a, 0xa3, 0x84, 0x44, 0x51, 0x69
		}
	},
	{
		.name = "modem.b26",
		.bytes = 472392u,
		.sha256 = {
			0xed, 0x19, 0xd9, 0xdc, 0xf9, 0x18, 0xaf, 0xe9,
			0x35, 0x88, 0xad, 0x8e, 0x01, 0x7e, 0x9d, 0x92,
			0x21, 0xdf, 0x65, 0x31, 0xa6, 0xd9, 0x0d, 0xe5,
			0xbc, 0x6c, 0x3e, 0x0e, 0xdc, 0x58, 0x38, 0xb7
		}
	},
	{
		.name = "modem.b27",
		.bytes = 72932u,
		.sha256 = {
			0x48, 0x25, 0xaf, 0xab, 0xe5, 0x64, 0xf9, 0x5f,
			0x72, 0x75, 0x5b, 0x75, 0x77, 0x4e, 0xe3, 0xec,
			0xf9, 0xfe, 0xc4, 0x5a, 0xd5, 0x52, 0xa4, 0xa1,
			0x34, 0x0d, 0xf5, 0xef, 0xda, 0x73, 0x54, 0x07
		}
	},
	{
		.name = "modem.b28",
		.bytes = 4984u,
		.sha256 = {
			0x1f, 0xa2, 0x2f, 0xbc, 0xe7, 0x04, 0x5c, 0xdd,
			0x67, 0x16, 0xfe, 0x59, 0x6f, 0x76, 0x8e, 0xad,
			0xd2, 0xb2, 0x39, 0xf2, 0x01, 0x12, 0xff, 0xb6,
			0x01, 0xc4, 0x77, 0xed, 0xef, 0xd3, 0x78, 0x74
		}
	},
	{
		.name = "modem.b29",
		.bytes = 176u,
		.sha256 = {
			0x23, 0x5f, 0x8c, 0x7f, 0xba, 0xc8, 0x9a, 0xa4,
			0x4a, 0x44, 0x72, 0xb3, 0x33, 0x88, 0x0c, 0x7c,
			0x8d, 0x79, 0x1f, 0x80, 0x07, 0x31, 0xf8, 0xab,
			0x2c, 0x01, 0x9c, 0xad, 0x8e, 0x43, 0x25, 0x75
		}
	}
};
const size_t gta4l_wifi_modem_pin_count =
    sizeof(gta4l_wifi_modem_pins) / sizeof(gta4l_wifi_modem_pins[0]);

/* ---- W2 modem firmware pin manifest ----------------------------------- */
const struct gta4l_wifi_firmware_pin *
gta4l_wifi_modem_pin_find(const char *name)
{
	size_t i;

	if (name == NULL) {
		return NULL;
	}
	for (i = 0; i < gta4l_wifi_modem_pin_count; i++) {
		if (wifi_name_equal(gta4l_wifi_modem_pins[i].name, name)) {
			return &gta4l_wifi_modem_pins[i];
		}
	}
	return NULL;
}


/* ---- W3 WLFW additions, SCM assign, GLINK native and rmtfs ------------ */
size_t
gta4l_wifi_wlfw_cal_report(uint8_t *out, size_t capacity,
    uint16_t transaction)
{
	struct gta4l_wifi_qmi_builder builder;

	gta4l_wifi_qmi_begin(&builder, out, capacity,
	    GTA4L_WIFI_QMI_REQUEST, transaction,
	    GTA4L_WIFI_WLFW_CAL_REPORT_REQ);
	gta4l_wifi_qmi_add_u8(&builder, 0x01u, 0u);
	return gta4l_wifi_qmi_finish(&builder);
}

int
gta4l_wifi_wlfw_parse_msa_info(
    const struct gta4l_wifi_qmi_message *message, uint64_t base,
    uint32_t size, struct gta4l_wifi_wlfw_msa_region *regions,
    size_t capacity, size_t *count)
{
	const uint8_t *data = NULL;
	uint16_t length = 0;
	uint16_t error = 0;
	uint64_t limit;
	size_t i;
	int status;

	if (message == NULL || count == NULL ||
	    (capacity != 0u && regions == NULL)) {
		return GTA4L_WIFI_FORMAT;
	}
	*count = 0u;
	status = gta4l_wifi_qmi_response(message, message->transaction,
	    GTA4L_WIFI_WLFW_MSA_INFO_REQ, &error);
	if (status != GTA4L_WIFI_OK) {
		return status;
	}
	status = gta4l_wifi_qmi_tlv(message, 0x03u, &data, &length);
	if (status == GTA4L_WIFI_ABSENT) {
		return GTA4L_WIFI_OK;
	}
	if (status != GTA4L_WIFI_OK || length < 1u) {
		return GTA4L_WIFI_FORMAT;
	}
	if ((size_t)data[0] > capacity ||
	    (size_t)length != 1u + (size_t)data[0] * 13u) {
		return GTA4L_WIFI_FORMAT;
	}
	limit = base + (uint64_t)size;
	if (limit < base) {
		return GTA4L_WIFI_FORMAT;
	}
	for (i = 0; i < (size_t)data[0]; i++) {
		const uint8_t *entry = data + 1u + i * 13u;
		uint64_t address = (uint64_t)wifi_get32(entry) |
		    ((uint64_t)wifi_get32(entry + 4u) << 32);
		uint32_t region_size = wifi_get32(entry + 8u);

		if (address < base || address > limit ||
		    (uint64_t)region_size > (uint64_t)size ||
		    (uint64_t)region_size > limit - address) {
			return GTA4L_WIFI_FORMAT;
		}
		regions[i].address = address;
		regions[i].size = region_size;
		regions[i].secure = entry[12];
	}
	*count = data[0];
	return GTA4L_WIFI_OK;
}

int
gta4l_wifi_scm_assign_mem(uint8_t *metadata, uint64_t metadata_pa,
    uint64_t address, uint64_t size, const uint32_t *from_vmids,
    size_t from_count, const struct gta4l_wifi_scm_vmperm *to,
    size_t to_count, struct gta4l_wifi_scm_call *call)
{
	size_t i;

	if (metadata == NULL || call == NULL || from_vmids == NULL ||
	    to == NULL || from_count == 0u || from_count > 4u ||
	    to_count == 0u || to_count > 4u ||
	    (metadata_pa & 63u) != 0u ||
	    metadata_pa > UINT64_MAX - 511u) {
		return GTA4L_WIFI_FORMAT;
	}
	memset(metadata, 0, 512u);
	for (i = 0; i < from_count; i++) {
		wifi_put32(metadata + i * 4u, from_vmids[i]);
	}
	wifi_put64(metadata + 64u, address);
	wifi_put64(metadata + 72u, size);
	for (i = 0; i < to_count; i++) {
		uint8_t *entry = metadata + 128u + i * 24u;

		wifi_put32(entry + 0u, to[i].vmid);
		wifi_put32(entry + 4u, to[i].perm);
		wifi_put32(entry + 8u, 0u);
		wifi_put32(entry + 12u, 0u);
	}
	/* Destination entries now run through +224; keep the call arguments
	 * page 64-byte aligned above them. */
	wifi_put64(metadata + 256u, (uint64_t)from_count * 4u);
	wifi_put64(metadata + 264u, metadata_pa + 128u);
	wifi_put64(metadata + 272u, (uint64_t)to_count * 24u);
	wifi_put64(metadata + 280u, 0u);
	memset(call, 0, sizeof(*call));
	call->function = gta4l_wifi_scm_function(GTA4L_WIFI_SCM_OWNER_SIP,
	    GTA4L_WIFI_SCM_SVC_MP, GTA4L_WIFI_SCM_MP_ASSIGN, 0);
	call->arginfo = 0x1117u;
	call->args[0] = metadata_pa + 64u;
	call->args[1] = 16u;
	call->args[2] = metadata_pa;
	call->args[3] = metadata_pa + 256u;
	return GTA4L_WIFI_OK;
}

int
gta4l_wifi_glink_init(struct gta4l_wifi_glink *glink,
    const struct gta4l_wifi_glink_io *io, uint32_t desc_offset,
    uint32_t tx_offset, uint32_t tx_bytes, uint32_t rx_offset,
    uint32_t rx_bytes)
{
	if (glink == NULL || io == NULL || io->read32 == NULL ||
	    io->write32 == NULL || io->barrier == NULL || io->kick == NULL ||
	    tx_bytes == 0u || rx_bytes == 0u ||
	    (desc_offset & 3u) != 0u || (tx_offset & 3u) != 0u ||
	    (rx_offset & 3u) != 0u || tx_bytes < 64u || rx_bytes < 64u) {
		return GTA4L_WIFI_FORMAT;
	}
	memset(glink, 0, sizeof(*glink));
	glink->io = io;
	glink->desc_offset = desc_offset;
	glink->tx_offset = tx_offset;
	glink->tx_bytes = tx_bytes;
	glink->rx_offset = rx_offset;
	glink->rx_bytes = rx_bytes;
	glink->lcid = GTA4L_WIFI_GLINK_LCID;
	glink->features = GTA4L_WIFI_GLINK_FEATURE_REUSE;
	return GTA4L_WIFI_OK;
}

int
gta4l_wifi_glink_config_intents(struct gta4l_wifi_glink *glink,
    uint8_t *const *buffers, const uint32_t *sizes, size_t count)
{
	size_t i;

	if (glink == NULL || glink->io == NULL || buffers == NULL ||
	    sizes == NULL || count == 0u ||
	    count > GTA4L_WIFI_GLINK_MAX_LOCAL_INTENTS ||
	    glink->version_sent != 0u || glink->channel_up != 0u) {
		return GTA4L_WIFI_FORMAT;
	}
	for (i = 0; i < count; i++) {
		if (buffers[i] == NULL || sizes[i] < 16u) {
			return GTA4L_WIFI_FORMAT;
		}
	}
	for (i = 0; i < count; i++) {
		glink->local[i].data = buffers[i];
		glink->local[i].size = sizes[i];
		glink->local[i].id = 0u;
		glink->local[i].fill = 0u;
	}
	glink->local_count = count;
	return GTA4L_WIFI_OK;
}

static int
wifi_glink_tx(struct gta4l_wifi_glink *glink, const uint8_t *header,
    uint32_t header_length, const uint8_t *data, uint32_t data_length)
{
	const struct gta4l_wifi_glink_io *io;
	uint32_t total;
	uint32_t head;
	uint32_t tail;
	uint32_t avail;
	uint32_t i;
	uint32_t at;

	if (glink == NULL || glink->io == NULL ||
	    (header == NULL && header_length != 0u) ||
	    (data == NULL && data_length != 0u)) {
		return GTA4L_WIFI_FORMAT;
	}
	if (glink->failed != 0u) {
		return GTA4L_WIFI_IO;
	}
	if (header_length > UINT32_MAX - data_length) {
		return GTA4L_WIFI_BOUNDS;
	}
	if (header_length + data_length > UINT32_MAX - 7u) {
		return GTA4L_WIFI_BOUNDS;
	}
	total = (header_length + data_length + 7u) & ~7u;
	if (total == 0u || total > glink->tx_bytes / 2u) {
		return GTA4L_WIFI_BOUNDS;
	}
	io = glink->io;
	io->barrier(io->context);
	head = io->read32(io->context, glink->desc_offset + 4u);
	tail = io->read32(io->context, glink->desc_offset);
	if (head >= glink->tx_bytes || tail >= glink->tx_bytes) {
		glink->failed = 1u;
		return GTA4L_WIFI_FORMAT;
	}
	avail = tail <= head ? glink->tx_bytes - head + tail : tail - head;
	if (avail < 16u || avail - 16u < total) {
		return GTA4L_WIFI_AGAIN;
	}
	for (i = 0u; i < total; i += 4u) {
		uint8_t bytes[4];
		uint32_t word;
		uint32_t b;

		for (b = 0u; b < 4u; b++) {
			uint32_t k = i + b;

			if (k < header_length) {
				bytes[b] = header[k];
			} else if (k - header_length < data_length) {
				bytes[b] = data[k - header_length];
			} else {
				bytes[b] = 0u;
			}
		}
		word = wifi_get32(bytes);
		io->write32(io->context, glink->tx_offset + head, word);
		head += 4u;
		if (head >= glink->tx_bytes) {
			head = 0u;
		}
	}
	io->barrier(io->context);
	io->write32(io->context, glink->desc_offset + 4u, head);
	io->barrier(io->context);
	io->kick(io->context);
	glink->tx_kicks++;
	glink->tx_messages++;
	(void)at;
	return GTA4L_WIFI_OK;
}

static int
wifi_glink_cmd(struct gta4l_wifi_glink *glink, uint16_t cmd,
    uint16_t param1, uint32_t param2)
{
	uint8_t header[8];

	wifi_put16(header + 0u, cmd);
	wifi_put16(header + 2u, param1);
	wifi_put32(header + 4u, param2);
	return wifi_glink_tx(glink, header, sizeof(header), NULL, 0u);
}

/* Control replies must survive a temporarily full transmit FIFO. When the
 * FIFO is full the frame is kept in order until a later poll drains it. */
static int
wifi_glink_control_tx(struct gta4l_wifi_glink *glink, const uint8_t *frame,
    uint32_t length)
{
	int status;

	if (glink == NULL || frame == NULL ||
	    length > GTA4L_WIFI_GLINK_PENDING_BYTES) {
		return GTA4L_WIFI_FORMAT;
	}
	if (glink->pending_count == 0u) {
		status = wifi_glink_tx(glink, frame, length, NULL, 0u);
		if (status != GTA4L_WIFI_AGAIN) {
			return status;
		}
	}
	if (glink->pending_count >= GTA4L_WIFI_GLINK_MAX_PENDING) {
		return GTA4L_WIFI_BOUNDS;
	}
	memcpy(glink->pending[glink->pending_count].frame, frame, length);
	glink->pending[glink->pending_count].length = length;
	glink->pending_count++;
	return GTA4L_WIFI_OK;
}

static int
wifi_glink_flush_pending(struct gta4l_wifi_glink *glink)
{
	while (glink->pending_count > 0u) {
		struct gta4l_wifi_glink_pending *pending =
		    &glink->pending[0];
		int status = wifi_glink_tx(glink, pending->frame,
		    pending->length, NULL, 0u);

		if (status != GTA4L_WIFI_OK) {
			return status;
		}
		glink->pending_count--;
		if (glink->pending_count > 0u) {
			memmove(&glink->pending[0], &glink->pending[1],
			    glink->pending_count *
			    sizeof(glink->pending[0]));
		}
	}
	return GTA4L_WIFI_OK;
}

static int
wifi_glink_control_cmd(struct gta4l_wifi_glink *glink, uint16_t cmd,
    uint16_t param1, uint32_t param2)
{
	uint8_t header[8];

	wifi_put16(header + 0u, cmd);
	wifi_put16(header + 2u, param1);
	wifi_put32(header + 4u, param2);
	return wifi_glink_control_tx(glink, header, sizeof(header));
}

static int
wifi_glink_intent(struct gta4l_wifi_glink *glink,
    struct gta4l_wifi_glink_local_intent *intent)
{
	uint8_t header[16];

	wifi_put16(header + 0u, GTA4L_WIFI_GLINK_CMD_INTENT);
	wifi_put16(header + 2u, glink->lcid);
	wifi_put32(header + 4u, 1u);
	wifi_put32(header + 8u, intent->size);
	wifi_put32(header + 12u, intent->id);
	return wifi_glink_control_tx(glink, header, sizeof(header));
}

static int
wifi_glink_open(struct gta4l_wifi_glink *glink, const char *name)
{
	size_t name_length;
	uint8_t header[32];
	size_t i;

	if (name == NULL) {
		return GTA4L_WIFI_FORMAT;
	}
	name_length = strlen(name) + 1u;
	if (name_length > 24u) {
		return GTA4L_WIFI_BOUNDS;
	}
	memset(header, 0, sizeof(header));
	wifi_put16(header + 0u, GTA4L_WIFI_GLINK_CMD_OPEN);
	wifi_put16(header + 2u, glink->lcid);
	wifi_put32(header + 4u, (uint32_t)name_length);
	for (i = 0u; i < name_length; i++) {
		header[8u + i] = (uint8_t)name[i];
	}
	return wifi_glink_control_tx(glink, header,
	    (uint32_t)(8u + ((name_length + 7u) & ~7u)));
}

int
gta4l_wifi_glink_start(struct gta4l_wifi_glink *glink)
{
	const struct gta4l_wifi_glink_io *io;
	size_t i;
	int status;

	if (glink == NULL || glink->io == NULL) {
		return GTA4L_WIFI_FORMAT;
	}
	io = glink->io;
	glink->rcid = 0u;
	glink->next_local_id = 0u;
	glink->version_sent = 0u;
	glink->remote_version_seen = 0u;
	glink->version_acked = 0u;
	glink->remote_open_seen = 0u;
	glink->local_open_sent = 0u;
	glink->open_ack_received = 0u;
	glink->channel_up = 0u;
	glink->failed = 0u;
	glink->features = GTA4L_WIFI_GLINK_FEATURE_REUSE;
	glink->lcid = GTA4L_WIFI_GLINK_LCID;
	glink->rx_messages = 0u;
	glink->tx_messages = 0u;
	glink->rx_data_bytes = 0u;
	glink->rx_errors = 0u;
	glink->tx_kicks = 0u;
	glink->last_command = 0u;
	glink->pending_count = 0u;
	memset(glink->pending, 0, sizeof(glink->pending));
	memset(glink->remote, 0, sizeof(glink->remote));
	for (i = 0u; i < glink->local_count; i++) {
		glink->local[i].id = 0u;
		glink->local[i].fill = 0u;
	}
	io->barrier(io->context);
	io->write32(io->context, glink->desc_offset + 8u, 0u);
	io->write32(io->context, glink->desc_offset + 4u, 0u);
	status = wifi_glink_control_cmd(glink,
	    GTA4L_WIFI_GLINK_CMD_VERSION, 1u, glink->features);
	if (status == GTA4L_WIFI_OK) {
		glink->version_sent = 1u;
	}
	return status;
}

int
gta4l_wifi_glink_request_intent(struct gta4l_wifi_glink *glink,
    uint32_t size)
{
	if (glink == NULL || size == 0u) {
		return GTA4L_WIFI_FORMAT;
	}
	if (glink->failed != 0u) {
		return GTA4L_WIFI_IO;
	}
	if (glink->channel_up == 0u) {
		return GTA4L_WIFI_AGAIN;
	}
	return wifi_glink_cmd(glink, GTA4L_WIFI_GLINK_CMD_RX_INTENT_REQ,
	    glink->lcid, size);
}

int
gta4l_wifi_glink_send(struct gta4l_wifi_glink *glink,
    const uint8_t *data, size_t length)
{
	uint8_t header[16];
	size_t i;

	if (glink == NULL || data == NULL || length == 0u) {
		return GTA4L_WIFI_FORMAT;
	}
	if (glink->failed != 0u) {
		return GTA4L_WIFI_IO;
	}
	if (glink->channel_up == 0u || glink->pending_count != 0u) {
		return GTA4L_WIFI_AGAIN;
	}
	if (length > UINT32_MAX) {
		return GTA4L_WIFI_BOUNDS;
	}
	for (i = 0; i < GTA4L_WIFI_GLINK_MAX_REMOTE_INTENTS; i++) {
		struct gta4l_wifi_glink_remote_intent *remote =
		    &glink->remote[i];
		int status;

		if (remote->valid == 0u || remote->busy != 0u ||
		    remote->size < length) {
			continue;
		}
		remote->busy = 1u;
		wifi_put16(header + 0u, GTA4L_WIFI_GLINK_CMD_TX_DATA);
		wifi_put16(header + 2u, glink->lcid);
		wifi_put32(header + 4u, remote->id);
		wifi_put32(header + 8u, (uint32_t)length);
		wifi_put32(header + 12u, 0u);
		status = wifi_glink_tx(glink, header, sizeof(header), data,
		    (uint32_t)length);
		if (status != GTA4L_WIFI_OK) {
			remote->busy = 0u;
		}
		return status;
	}
	return GTA4L_WIFI_AGAIN;
}

static int
wifi_glink_rx_peek(struct gta4l_wifi_glink *glink, uint32_t offset,
    uint8_t *destination, uint32_t bytes)
{
	const struct gta4l_wifi_glink_io *io;
	uint32_t tail;
	uint32_t position;
	uint32_t i;

	if (glink == NULL || glink->io == NULL ||
	    (destination == NULL && bytes != 0u)) {
		return GTA4L_WIFI_FORMAT;
	}
	io = glink->io;
	io->barrier(io->context);
	tail = io->read32(io->context, glink->desc_offset + 8u);
	if (tail >= glink->rx_bytes ||
	    offset >= glink->rx_bytes || bytes > glink->rx_bytes) {
		return GTA4L_WIFI_BOUNDS;
	}
	position = tail + offset;
	if (position >= glink->rx_bytes) {
		position -= glink->rx_bytes;
	}
	for (i = 0u; i < bytes; i++) {
		uint32_t at = position & ~3u;
		uint32_t word = io->read32(io->context,
		    glink->rx_offset + at);

		destination[i] = (uint8_t)(word >> (8u * (position & 3u)));
		position++;
		if (position == glink->rx_bytes) {
			position = 0u;
		}
	}
	return GTA4L_WIFI_OK;
}

static int
wifi_glink_rx_advance(struct gta4l_wifi_glink *glink, uint32_t count)
{
	const struct gta4l_wifi_glink_io *io;
	uint32_t tail;

	if (glink == NULL || glink->io == NULL ||
	    count > glink->rx_bytes) {
		return GTA4L_WIFI_BOUNDS;
	}
	io = glink->io;
	tail = io->read32(io->context, glink->desc_offset + 8u);
	if (tail >= glink->rx_bytes) {
		return GTA4L_WIFI_FORMAT;
	}
	tail += count;
	if (tail >= glink->rx_bytes) {
		tail -= glink->rx_bytes;
	}
	io->barrier(io->context);
	io->write32(io->context, glink->desc_offset + 8u, tail);
	return GTA4L_WIFI_OK;
}

#define GTA4L_WIFI_GLINK_POLL_MAX 64u

int
gta4l_wifi_glink_poll(struct gta4l_wifi_glink *glink)
{
	const struct gta4l_wifi_glink_io *io;
	uint32_t processed;
	int pending_status;

	if (glink == NULL || glink->io == NULL) {
		return GTA4L_WIFI_FORMAT;
	}
	if (glink->failed != 0u) {
		return GTA4L_WIFI_IO;
	}
	io = glink->io;
	pending_status = wifi_glink_flush_pending(glink);
	if (pending_status != GTA4L_WIFI_OK) {
		return pending_status;
	}
	for (processed = 0u; processed < GTA4L_WIFI_GLINK_POLL_MAX;
	    processed++) {
		uint8_t header[8];
		uint32_t head;
		uint32_t tail;
		uint32_t avail;
		uint16_t cmd;
		uint16_t param1;
		uint32_t param2;

		io->barrier(io->context);
		head = io->read32(io->context, glink->desc_offset + 12u);
		tail = io->read32(io->context, glink->desc_offset + 8u);
		if (head >= glink->rx_bytes ||
		    tail >= glink->rx_bytes) {
			glink->rx_errors++;
			glink->failed = 1u;
			return GTA4L_WIFI_FORMAT;
		}
		avail = head >= tail ? head - tail :
		    glink->rx_bytes - tail + head;
		if (avail < 8u) {
			return GTA4L_WIFI_OK;
		}
		if (wifi_glink_rx_peek(glink, 0u, header, 8u) !=
		    GTA4L_WIFI_OK) {
			glink->rx_errors++;
			glink->failed = 1u;
			return GTA4L_WIFI_FORMAT;
		}
		cmd = wifi_get16(header + 0u);
		param1 = wifi_get16(header + 2u);
		param2 = wifi_get32(header + 4u);
		glink->last_command = cmd;
		if (cmd == GTA4L_WIFI_GLINK_CMD_VERSION ||
		    cmd == GTA4L_WIFI_GLINK_CMD_VERSION_ACK) {
			uint32_t features = glink->features & param2;
			int status;

			status = wifi_glink_rx_advance(glink, 8u);
			if (status != GTA4L_WIFI_OK) {
				return status;
			}
			if (cmd == GTA4L_WIFI_GLINK_CMD_VERSION) {
				glink->remote_version_seen = 1u;
				glink->features = features;
				status = wifi_glink_control_cmd(glink,
				    GTA4L_WIFI_GLINK_CMD_VERSION_ACK, 1u,
				    features);
			} else {
				glink->version_acked = 1u;
				status = GTA4L_WIFI_OK;
				if (features != glink->features) {
					glink->features = features;
					status = wifi_glink_control_cmd(glink,
					    GTA4L_WIFI_GLINK_CMD_VERSION,
					    1u, features);
				}
			}
			if (status != GTA4L_WIFI_OK) {
				return status;
			}
		} else if (cmd == GTA4L_WIFI_GLINK_CMD_OPEN) {
			uint32_t name_length = param2 & 0xffffu;
			uint32_t extra;
			uint8_t name[33];
			uint32_t copy;
			int status;

			if (name_length > 1024u) {
				glink->rx_errors++;
				glink->failed = 1u;
				return GTA4L_WIFI_FORMAT;
			}
			extra = (name_length + 7u) & ~7u;
			if (extra > glink->rx_bytes - 8u) {
				glink->rx_errors++;
				glink->failed = 1u;
				return GTA4L_WIFI_FORMAT;
			}
			if (avail < 8u + extra) {
				return GTA4L_WIFI_OK;
			}
			memset(name, 0, sizeof(name));
			copy = name_length < 32u ? name_length : 32u;
			if (copy != 0u &&
			    wifi_glink_rx_peek(glink, 8u, name, copy) !=
			    GTA4L_WIFI_OK) {
				return GTA4L_WIFI_FORMAT;
			}
			status = wifi_glink_rx_advance(glink, 8u + extra);
			if (status != GTA4L_WIFI_OK) {
				return status;
			}
			if ((name_length == 7u || name_length == 6u) &&
			    memcmp(name, "IPCRTR", 6u) == 0 &&
			    glink->remote_open_seen == 0u && param1 != 0u) {
				uint8_t ack[8];

				glink->rcid = param1;
				glink->remote_open_seen = 1u;
				wifi_put16(ack + 0u,
				    GTA4L_WIFI_GLINK_CMD_OPEN_ACK);
				wifi_put16(ack + 2u, param1);
				wifi_put32(ack + 4u, 0u);
				status = wifi_glink_control_tx(glink, ack,
				    sizeof(ack));
				if (status != GTA4L_WIFI_OK) {
					return status;
				}
				status = wifi_glink_open(glink, "IPCRTR");
				if (status != GTA4L_WIFI_OK) {
					return status;
				}
				glink->local_open_sent = 1u;
			}
		} else if (cmd == GTA4L_WIFI_GLINK_CMD_OPEN_ACK) {
			int status = wifi_glink_rx_advance(glink, 8u);

			if (status != GTA4L_WIFI_OK) {
				return status;
			}
			if (param1 == glink->lcid &&
			    glink->open_ack_received == 0u) {
				size_t i;

				glink->open_ack_received = 1u;
				glink->channel_up = 1u;
				size_t advertise = glink->local_count;

				if (glink->reserved < advertise) {
					advertise -= glink->reserved;
				}
				for (i = 0u; i < advertise; i++) {
					if (glink->local[i].data == NULL ||
					    glink->local[i].size < 16u) {
						continue;
					}
					glink->local[i].id =
					    ++glink->next_local_id;
					glink->local[i].fill = 0u;
					status = wifi_glink_intent(glink,
					    &glink->local[i]);
					if (status != GTA4L_WIFI_OK) {
						return status;
					}
				}
			}
		} else if (cmd == GTA4L_WIFI_GLINK_CMD_CLOSE) {
			uint8_t ack[8];
			int status = wifi_glink_rx_advance(glink, 8u);

			if (status != GTA4L_WIFI_OK) {
				return status;
			}
			if (glink->rcid == 0u || param1 != glink->rcid) {
				glink->rx_errors++;
				continue;
			}
			wifi_put16(ack + 0u,
			    GTA4L_WIFI_GLINK_CMD_CLOSE_ACK);
			wifi_put16(ack + 2u, param1);
			wifi_put32(ack + 4u, 0u);
			status = wifi_glink_control_tx(glink, ack,
			    sizeof(ack));
			if (status != GTA4L_WIFI_OK) {
				return status;
			}
			glink->channel_up = 0u;
		} else if (cmd == GTA4L_WIFI_GLINK_CMD_CLOSE_ACK ||
		    cmd == GTA4L_WIFI_GLINK_CMD_SIGNALS ||
		    cmd == GTA4L_WIFI_GLINK_CMD_RX_INTENT_REQ_ACK) {
			int status = wifi_glink_rx_advance(glink, 8u);
			uint16_t expected = cmd ==
			    GTA4L_WIFI_GLINK_CMD_CLOSE_ACK ?
			    glink->lcid : glink->rcid;

			if (status != GTA4L_WIFI_OK) {
				return status;
			}
			if ((cmd != GTA4L_WIFI_GLINK_CMD_CLOSE_ACK &&
			    glink->rcid == 0u) || param1 != expected) {
				glink->rx_errors++;
			} else if (cmd == GTA4L_WIFI_GLINK_CMD_CLOSE_ACK) {
				glink->channel_up = 0u;
			}
		} else if (cmd == GTA4L_WIFI_GLINK_CMD_INTENT) {
			uint32_t count = param2;
			uint32_t length;
			uint32_t padded;
			uint32_t i;
			int status;

			if (count > (glink->rx_bytes - 8u) / 8u) {
				glink->rx_errors++;
				glink->failed = 1u;
				return GTA4L_WIFI_FORMAT;
			}
			length = 8u + 8u * count;
			padded = (length + 7u) & ~7u;
			if (avail < padded) {
				return GTA4L_WIFI_OK;
			}
			if (glink->rcid == 0u || param1 != glink->rcid) {
				glink->rx_errors++;
				status = wifi_glink_rx_advance(glink,
				    padded);
				if (status != GTA4L_WIFI_OK) {
					return status;
				}
				continue;
			}
			for (i = 0u; i < count; i++) {
				uint8_t pair[8];
				uint32_t size;
				uint32_t id;
				size_t r;

				if (wifi_glink_rx_peek(glink,
				    8u + 8u * i, pair, 8u) !=
				    GTA4L_WIFI_OK) {
					return GTA4L_WIFI_FORMAT;
				}
				size = wifi_get32(pair + 0u);
				id = wifi_get32(pair + 4u);
				for (r = 0u;
				    r < GTA4L_WIFI_GLINK_MAX_REMOTE_INTENTS;
				    r++) {
					if (glink->remote[r].valid != 0u) {
						continue;
					}
					glink->remote[r].valid = 1u;
					glink->remote[r].busy = 0u;
					glink->remote[r].size = size;
					glink->remote[r].id = id;
					break;
				}
				if (r == GTA4L_WIFI_GLINK_MAX_REMOTE_INTENTS) {
					size_t replace =
					    GTA4L_WIFI_GLINK_MAX_REMOTE_INTENTS;

					for (r = 0u; r <
					    GTA4L_WIFI_GLINK_MAX_REMOTE_INTENTS;
					    r++) {
						if (glink->remote[r].busy != 0u ||
						    glink->remote[r].size >= size) {
							continue;
						}
						if (replace ==
						    GTA4L_WIFI_GLINK_MAX_REMOTE_INTENTS ||
						    glink->remote[r].size <
						    glink->remote[replace].size) {
							replace = r;
						}
					}
					if (replace !=
					    GTA4L_WIFI_GLINK_MAX_REMOTE_INTENTS) {
						glink->remote[replace].valid = 1u;
						glink->remote[replace].busy = 0u;
						glink->remote[replace].size = size;
						glink->remote[replace].id = id;
					} else {
						glink->rx_errors++;
					}
				}
			}
			status = wifi_glink_rx_advance(glink, padded);
			if (status != GTA4L_WIFI_OK) {
				return status;
			}
		} else if (cmd == GTA4L_WIFI_GLINK_CMD_RX_DONE ||
		    cmd == GTA4L_WIFI_GLINK_CMD_RX_DONE_W_REUSE) {
			size_t r;
			int status = wifi_glink_rx_advance(glink, 8u);

			if (status != GTA4L_WIFI_OK) {
				return status;
			}
			if (glink->rcid == 0u || param1 != glink->rcid) {
				glink->rx_errors++;
				continue;
			}
			for (r = 0u;
			    r < GTA4L_WIFI_GLINK_MAX_REMOTE_INTENTS; r++) {
				if (glink->remote[r].valid == 0u ||
				    glink->remote[r].id != param2) {
					continue;
				}
				glink->remote[r].busy = 0u;
				if (cmd == GTA4L_WIFI_GLINK_CMD_RX_DONE) {
					glink->remote[r].valid = 0u;
				}
			}
		} else if (cmd == GTA4L_WIFI_GLINK_CMD_RX_INTENT_REQ) {
			uint32_t need = param2 < 1024u ? 1024u : param2;
			size_t i;
			int granted = 0;
			int status = wifi_glink_rx_advance(glink, 8u);

			if (status != GTA4L_WIFI_OK) {
				return status;
			}
			if (glink->rcid == 0u || param1 != glink->rcid) {
				glink->rx_errors++;
				continue;
			}
			for (i = 0u; i < glink->local_count; i++) {
				if (glink->local[i].id != 0u ||
				    glink->local[i].data == NULL ||
				    glink->local[i].size < need) {
					continue;
				}
				glink->local[i].fill = 0u;
				glink->local[i].id =
				    ++glink->next_local_id;
				status = wifi_glink_intent(glink,
				    &glink->local[i]);
				if (status != GTA4L_WIFI_OK) {
					return status;
				}
				granted = 1;
				break;
			}
			status = wifi_glink_control_cmd(glink,
			    GTA4L_WIFI_GLINK_CMD_RX_INTENT_REQ_ACK,
			    glink->lcid, (uint32_t)granted);
			if (status != GTA4L_WIFI_OK) {
				return status;
			}
		} else if (cmd == GTA4L_WIFI_GLINK_CMD_TX_DATA ||
		    cmd == GTA4L_WIFI_GLINK_CMD_TX_DATA_CONT) {
			uint8_t sizes[8];
			uint32_t chunk;
			uint32_t left;
			uint32_t padded;
			int slot = -1;
			size_t i;
			int status;

			if (avail < 16u) {
				return GTA4L_WIFI_OK;
			}
			if (wifi_glink_rx_peek(glink, 8u, sizes, 8u) !=
			    GTA4L_WIFI_OK) {
				return GTA4L_WIFI_FORMAT;
			}
			chunk = wifi_get32(sizes + 0u);
			left = wifi_get32(sizes + 4u);
			if (chunk > glink->rx_bytes - 16u) {
				glink->rx_errors++;
				glink->failed = 1u;
				return GTA4L_WIFI_FORMAT;
			}
			padded = (16u + chunk + 7u) & ~7u;
			if (avail < padded) {
				return GTA4L_WIFI_OK;
			}
			if (glink->rcid == 0u || param1 != glink->rcid) {
				glink->rx_errors++;
				status = wifi_glink_rx_advance(glink,
				    padded);
				if (status != GTA4L_WIFI_OK) {
					return status;
				}
				continue;
			}
			for (i = 0u; i < glink->local_count; i++) {
				if (glink->local[i].id == param2) {
					slot = (int)i;
					break;
				}
			}
			if (slot < 0 ||
			    glink->local[slot].fill > glink->local[slot].size ||
			    chunk > glink->local[slot].size -
			    glink->local[slot].fill) {
				glink->rx_errors++;
				status = wifi_glink_rx_advance(glink,
				    padded);
				if (status != GTA4L_WIFI_OK) {
					return status;
				}
				continue;
			}
			if (chunk != 0u &&
			    wifi_glink_rx_peek(glink, 16u,
			    glink->local[slot].data +
			    glink->local[slot].fill, chunk) !=
			    GTA4L_WIFI_OK) {
				return GTA4L_WIFI_FORMAT;
			}
			glink->local[slot].fill += chunk;
			status = wifi_glink_rx_advance(glink, padded);
			if (status != GTA4L_WIFI_OK) {
				return status;
			}
			if (left == 0u) {
				uint8_t *buffer =
				    glink->local[slot].data;
				uint32_t length =
				    glink->local[slot].fill;

				glink->local[slot].fill = 0u;
				glink->rx_data_bytes += length;
				glink->rx_messages++;
				if (glink->data_cb != NULL) {
					glink->data_cb(glink->data_context,
					    buffer, length);
				}
				if ((glink->features &
				    GTA4L_WIFI_GLINK_FEATURE_REUSE) != 0u) {
					status = wifi_glink_control_cmd(glink,
					    GTA4L_WIFI_GLINK_CMD_RX_DONE_W_REUSE,
					    glink->lcid, param2);
				} else {
					status = wifi_glink_control_cmd(glink,
					    GTA4L_WIFI_GLINK_CMD_RX_DONE,
					    glink->lcid, param2);
					if (status == GTA4L_WIFI_OK) {
						glink->local[slot].id =
						    ++glink->next_local_id;
						glink->local[slot].fill = 0u;
						status = wifi_glink_intent(
						    glink,
						    &glink->local[slot]);
					}
				}
				if (status != GTA4L_WIFI_OK) {
					return status;
				}
			}
		} else if (cmd == GTA4L_WIFI_GLINK_CMD_READ_NOTIF) {
			int status = wifi_glink_rx_advance(glink, 8u);

			if (status != GTA4L_WIFI_OK) {
				return status;
			}
			io->barrier(io->context);
			io->kick(io->context);
		} else {
			glink->rx_errors++;
			glink->failed = 1u;
			return GTA4L_WIFI_UNSUPPORTED;
		}
		if (glink->pending_count != 0u) {
			pending_status = wifi_glink_flush_pending(glink);
			if (pending_status != GTA4L_WIFI_OK) {
				return pending_status;
			}
		}
	}
	return GTA4L_WIFI_OK;
}

void
gta4l_wifi_rmtfs_init(struct gta4l_wifi_rmtfs *rmtfs, uint8_t *shared,
    uint64_t shared_pa, uint32_t shared_size)
{
	if (rmtfs == NULL) {
		return;
	}
	memset(rmtfs, 0, sizeof(*rmtfs));
	rmtfs->shared = shared;
	rmtfs->shared_pa = shared_pa;
	rmtfs->shared_size = shared_size;
}

int
gta4l_wifi_rmtfs_add_file(struct gta4l_wifi_rmtfs *rmtfs,
    const char *path, uint8_t *data, uint32_t bytes)
{
	size_t length;
	size_t i;

	if (rmtfs == NULL || path == NULL || data == NULL || bytes == 0u ||
	    rmtfs->file_count >= GTA4L_WIFI_RMTFS_MAX_FILES ||
	    rmtfs->shared == NULL || rmtfs->shared_size <
	    GTA4L_WIFI_RMTFS_SECTOR_BYTES) {
		return GTA4L_WIFI_FORMAT;
	}
	length = strlen(path);
	if (length == 0u || length >= sizeof(rmtfs->files[0].path)) {
		return GTA4L_WIFI_BOUNDS;
	}
	for (i = 0; i < rmtfs->file_count; i++) {
		if (strlen(rmtfs->files[i].path) == length &&
		    memcmp(rmtfs->files[i].path, path, length) == 0) {
			return GTA4L_WIFI_MISMATCH;
		}
	}
	memset(&rmtfs->files[rmtfs->file_count], 0,
	    sizeof(rmtfs->files[rmtfs->file_count]));
	memcpy(rmtfs->files[rmtfs->file_count].path, path, length);
	rmtfs->files[rmtfs->file_count].data = data;
	rmtfs->files[rmtfs->file_count].bytes = bytes;
	rmtfs->file_count++;
	return GTA4L_WIFI_OK;
}

static size_t
wifi_rmtfs_add_result(struct gta4l_wifi_qmi_builder *builder,
    uint16_t result, uint16_t error)
{
	uint8_t value[4];

	wifi_put16(value + 0u, result);
	wifi_put16(value + 2u, error);
	gta4l_wifi_qmi_add_tlv(builder, 0x02u, value, sizeof(value));
	return gta4l_wifi_qmi_finish(builder);
}

int
gta4l_wifi_rmtfs_handle(struct gta4l_wifi_rmtfs *rmtfs,
    const uint8_t *request, size_t length, uint8_t *response,
    size_t capacity, size_t *response_length)
{
	struct gta4l_wifi_qmi_message message;
	struct gta4l_wifi_qmi_builder builder;
	const uint8_t *value = NULL;
	uint16_t value_length = 0;
	uint16_t result = 0u;
	uint16_t error = 0u;
	uint32_t caller = 0u;
	int known = 1;
	int status;

	if (rmtfs == NULL || response_length == NULL) {
		return GTA4L_WIFI_FORMAT;
	}
	*response_length = 0u;
	status = gta4l_wifi_qmi_parse(request, length, &message);
	if (status != GTA4L_WIFI_OK ||
	    message.type != GTA4L_WIFI_QMI_REQUEST) {
		return GTA4L_WIFI_FORMAT;
	}
	rmtfs->requests++;
	rmtfs->last_message_id = message.message_id;
	rmtfs->last_result = 0u;
	rmtfs->last_error = 0u;
	rmtfs->last_caller = 0u;
	rmtfs->last_direction = 0u;
	rmtfs->last_entries = 0u;
	rmtfs->last_first_sector = 0u;
	rmtfs->last_first_count = 0u;
	rmtfs->last_first_phys = 0u;
	switch (message.message_id) {
	case GTA4L_WIFI_RMTFS_CMD_OPEN:
		if (gta4l_wifi_qmi_tlv(&message, 0x01u, &value,
		    &value_length) != GTA4L_WIFI_OK) {
			result = 1u;
			error = 1u;
			break;
		}
		{
			size_t index;
			int found = -1;

			for (index = 0; index < rmtfs->file_count;
			    index++) {
				const char *path = rmtfs->files[index].path;
				size_t path_length = strlen(path);

				if (value_length == path_length &&
				    memcmp(value, path, path_length) == 0) {
					found = (int)index;
					break;
				}
				if (value_length == path_length + 1u &&
				    memcmp(value, path, path_length) == 0 &&
				    value[path_length] == 0u) {
					found = (int)index;
					break;
				}
			}
			if (found < 0) {
				result = 1u;
				error = 1u;
			} else {
				caller = (uint32_t)found + 1u;
				rmtfs->opened[found]++;
			}
		}
		break;
	case GTA4L_WIFI_RMTFS_CMD_CLOSE:
		break;
	case GTA4L_WIFI_RMTFS_CMD_RW_IOVEC:
		{
			uint8_t direction = 0u;
			const uint8_t *iov = NULL;
			uint16_t iov_length = 0;
			int valid = 1;
			size_t entry;
			size_t entries;
			struct gta4l_wifi_rmtfs_file *file = NULL;

			if (gta4l_wifi_qmi_tlv(&message, 0x01u, &value,
			    &value_length) == GTA4L_WIFI_OK &&
			    value_length >= 4u) {
				caller = wifi_get32(value);
				rmtfs->last_caller = caller;
			} else {
				valid = 0;
			}
			if (gta4l_wifi_qmi_tlv(&message, 0x02u, &value,
			    &value_length) == GTA4L_WIFI_OK &&
			    value_length >= 1u) {
				direction = value[0];
				if (direction > 1u) {
					valid = 0;
				}
			} else {
				valid = 0;
			}
			if (gta4l_wifi_qmi_tlv(&message, 0x03u, &iov,
			    &iov_length) == GTA4L_WIFI_OK &&
			    iov_length >= 1u) {
				entries = iov[0];
				if ((size_t)iov_length !=
				    1u + entries * 12u) {
					valid = 0;
				}
			} else {
				entries = 0u;
				valid = 0;
			}
			rmtfs->last_direction = direction;
			rmtfs->last_entries = entries > 255u ? 255u :
			    (uint8_t)entries;
			if (entries >= 1u && valid != 0) {
				rmtfs->last_first_sector = wifi_get32(iov + 1u);
				rmtfs->last_first_phys = wifi_get32(iov + 5u);
				rmtfs->last_first_count = wifi_get32(iov + 9u);
			}
			if (caller == 0u || caller > rmtfs->file_count) {
				valid = 0;
			} else {
				file = &rmtfs->files[caller - 1u];
			}
			if (!valid || file == NULL || rmtfs->shared == NULL ||
			    rmtfs->shared_size <
			    GTA4L_WIFI_RMTFS_SECTOR_BYTES) {
				result = 1u;
				error = 2u;
				break;
			}
			for (entry = 0u; entry < entries && result == 0u;
			    entry++) {
				const uint8_t *raw = iov + 1u + entry * 12u;
				uint32_t sector_address = wifi_get32(raw);
				uint32_t physical = wifi_get32(raw + 4u);
				uint32_t count = wifi_get32(raw + 8u);
				uint32_t s;

				for (s = 0u; s < count; s++) {
					uint64_t sector =
					    ((uint64_t)sector_address + s) *
					    GTA4L_WIFI_RMTFS_SECTOR_BYTES;
					uint64_t phys =
					    (uint64_t)physical +
					    (uint64_t)s *
					    GTA4L_WIFI_RMTFS_SECTOR_BYTES;
					uint32_t offset;

					if (sector >
					    (uint64_t)file->bytes ||
					    (uint64_t)file->bytes - sector <
					    GTA4L_WIFI_RMTFS_SECTOR_BYTES ||
					    phys < rmtfs->shared_pa ||
					    phys - rmtfs->shared_pa >
					    (uint64_t)rmtfs->shared_size -
					    GTA4L_WIFI_RMTFS_SECTOR_BYTES) {
						result = 1u;
						error = 1u;
						break;
					}
					offset = (uint32_t)(phys -
					    rmtfs->shared_pa);
					if (direction != 0u) {
						memcpy(file->data + sector,
						    rmtfs->shared + offset,
						    GTA4L_WIFI_RMTFS_SECTOR_BYTES);
						rmtfs->sectors_written++;
					} else {
						memcpy(rmtfs->shared + offset,
						    file->data + sector,
						    GTA4L_WIFI_RMTFS_SECTOR_BYTES);
						rmtfs->sectors_read++;
					}
				}
			}
		}
		break;
	case GTA4L_WIFI_RMTFS_CMD_ALLOC_BUFF:
		if (gta4l_wifi_qmi_tlv(&message, 0x02u, &value,
		    &value_length) != GTA4L_WIFI_OK ||
		    value_length < 4u) {
			result = 1u;
			error = 1u;
			break;
		}
		if (wifi_get32(value) > rmtfs->shared_size ||
		    rmtfs->shared == NULL) {
			result = 1u;
			error = 1u;
		}
		break;
	case GTA4L_WIFI_RMTFS_CMD_GET_DEV_ERROR:
		break;
	default:
		known = 0;
		break;
	}
	if (known == 0) {
		return GTA4L_WIFI_UNSUPPORTED;
	}
	if (result != 0u) {
		rmtfs->errors++;
	}
	rmtfs->last_result = result;
	rmtfs->last_error = error;
	rmtfs->last_caller = caller;
	gta4l_wifi_qmi_begin(&builder, response, capacity,
	    GTA4L_WIFI_QMI_RESPONSE, message.transaction,
	    message.message_id);
	*response_length = wifi_rmtfs_add_result(&builder, result, error);
	if (*response_length == 0u) {
		return GTA4L_WIFI_FORMAT;
	}
	if (result == 0u && message.message_id ==
	    GTA4L_WIFI_RMTFS_CMD_OPEN) {
		gta4l_wifi_qmi_add_u32(&builder, 0x10u, caller);
		*response_length = gta4l_wifi_qmi_finish(&builder);
	} else if (result == 0u && message.message_id ==
	    GTA4L_WIFI_RMTFS_CMD_ALLOC_BUFF) {
		gta4l_wifi_qmi_add_u64(&builder, 0x10u,
		    rmtfs->shared_pa);
		*response_length = gta4l_wifi_qmi_finish(&builder);
	} else if (result == 0u && message.message_id ==
	    GTA4L_WIFI_RMTFS_CMD_GET_DEV_ERROR) {
		gta4l_wifi_qmi_add_u8(&builder, 0x10u, 0u);
		*response_length = gta4l_wifi_qmi_finish(&builder);
	}
	if (*response_length == 0u) {
		return GTA4L_WIFI_FORMAT;
	}
	return GTA4L_WIFI_OK;
}

/* ---- W4 stage-1 SMMU programming, CE/HTC/WMI-TLV/HTT/scan ------------ */
int
gta4l_wifi_smmu_config_build(struct gta4l_wifi_smmu_config *config,
    uint32_t smr_index, uint32_t cb, uint64_t l1_pa)
{
	if (config == NULL || smr_index >= GTA4L_WIFI_SMMU_MAX_STREAMS ||
	    cb >= GTA4L_WIFI_SMMU_MAX_CB || l1_pa == 0u ||
	    (l1_pa & (GTA4L_WIFI_SMMU_PAGE_SIZE - 1u)) != 0u ||
	    (l1_pa & ~GTA4L_WIFI_SMMU_PTE_ADDR_MASK) != 0u) {
		return GTA4L_WIFI_FORMAT;
	}
	memset(config, 0, sizeof(*config));
	config->cbar = GTA4L_WIFI_SMMU_CBAR_S1;
	config->cba2r = GTA4L_WIFI_SMMU_CBA2R_VA64;
	config->tcr = GTA4L_WIFI_SMMU_TCR_S1;
	config->tcr2 = GTA4L_WIFI_SMMU_TCR2_S1;
	config->mair0 = GTA4L_WIFI_SMMU_MAIR0_S1;
	config->mair1 = GTA4L_WIFI_SMMU_MAIR1_S1;
	config->sctlr = GTA4L_WIFI_SMMU_SCTLR_S1;
	config->smr = GTA4L_WIFI_SMMU_SMR_WLAN;
	config->s2cr = cb & GTA4L_WIFI_SMMU_S2CR_CBNDX_MASK;
	config->ttbr0 = (l1_pa & GTA4L_WIFI_SMMU_PTE_ADDR_MASK) |
	    ((uint64_t)(cb & 0xffu) << 48);
	return GTA4L_WIFI_OK;
}

const struct gta4l_wifi_ce_host_cfg gta4l_wifi_ce_host_cfg[] = {
	{ 0u, 16u, 2048u, 0u, 1u },
	{ 0u, 0u, 2048u, 512u, 2u },
	{ 0u, 0u, 2048u, 64u, 2u },
	{ 0u, 32u, 2048u, 0u, 1u },
	{ GTA4L_WIFI_CE_ATTR_DIS_INTR, 2048u, 256u, 0u, 1u },
	{ 0u, 0u, 512u, 512u, 2u },
	{ 0u, 0u, 0u, 0u, 0u },
	{ 0u, 2u, 2048u, 2u, 0u },
	{ 0u, 0u, 2048u, 128u, 0u },
	{ 0u, 0u, 2048u, 64u, 2u },
	{ 0u, 0u, 2048u, 64u, 2u },
	{ 0u, 0u, 2048u, 64u, 2u }
};
const size_t gta4l_wifi_ce_host_cfg_count =
    sizeof(gta4l_wifi_ce_host_cfg) / sizeof(gta4l_wifi_ce_host_cfg[0]);

void
gta4l_wifi_ce_desc_build(uint8_t desc[GTA4L_WIFI_CE_DESC_BYTES],
    uint32_t iova, uint16_t bytes, uint16_t flags, int gather)
{
	if (desc == NULL) {
		return;
	}
	memset(desc, 0, GTA4L_WIFI_CE_DESC_BYTES);
	wifi_put32(desc + 0, iova);
	wifi_put32(desc + 4, gather != 0 ? GTA4L_WIFI_CE_DESC_HIGH_GATHER :
	    0u);
	wifi_put16(desc + 8, bytes);
	wifi_put16(desc + 10, flags);
}

int
gta4l_wifi_htc_service_map(uint16_t service, uint8_t *uplink,
    uint8_t *downlink)
{
	static const struct {
		uint16_t service;
		uint8_t direction;
		uint8_t pipe;
	} services[] = {
		{ 0x0104u, 2u, 3u }, { 0x0104u, 1u, 2u },
		{ 0x0102u, 2u, 3u }, { 0x0102u, 1u, 2u },
		{ 0x0101u, 2u, 3u }, { 0x0101u, 1u, 2u },
		{ 0x0103u, 2u, 3u }, { 0x0103u, 1u, 2u },
		{ 0x0100u, 2u, 3u }, { 0x0100u, 1u, 2u },
		{ 0x0001u, 2u, 0u }, { 0x0001u, 1u, 2u },
		{ 0xfe00u, 2u, 0u }, { 0xfe00u, 1u, 2u },
		{ 0x0300u, 2u, 4u }, { 0x0300u, 1u, 1u },
		{ 0xfe00u, 2u, 5u }, { 0x0301u, 1u, 9u },
		{ 0x0302u, 1u, 10u }, { 0x0600u, 1u, 11u },
		{ 0x0000u, 0u, 0u }
	};
	int up = 0;
	int down = 0;
	size_t i;

	if (uplink == NULL || downlink == NULL) {
		return GTA4L_WIFI_FORMAT;
	}
	*uplink = 0xffu;
	*downlink = 0xffu;
	for (i = 0u; i < sizeof(services) / sizeof(services[0]); i++) {
		if (services[i].service != service ||
		    services[i].direction == 0u) {
			continue;
		}
		if (services[i].direction == 1u ||
		    services[i].direction == 3u) {
			*downlink = services[i].pipe;
			down = 1;
		}
		if (services[i].direction == 2u ||
		    services[i].direction == 3u) {
			*uplink = services[i].pipe;
			up = 1;
		}
	}
	return (up != 0 && down != 0) ? GTA4L_WIFI_OK :
	    GTA4L_WIFI_UNSUPPORTED;
}

int
gta4l_wifi_htc_parse_ready(const uint8_t *data, size_t length,
    struct gta4l_wifi_htc_ready *ready)
{
	if (data == NULL || ready == NULL || length < 8u ||
	    wifi_get16(data) != GTA4L_WIFI_HTC_MSG_READY) {
		return GTA4L_WIFI_FORMAT;
	}
	memset(ready, 0, sizeof(*ready));
	ready->credit_count = wifi_get16(data + 2);
	ready->credit_size = wifi_get16(data + 4);
	ready->max_endpoints = data[6];
	if (ready->credit_size == 0u || ready->max_endpoints == 0u) {
		return GTA4L_WIFI_FORMAT;
	}
	if (length >= 12u) {
		ready->extended = 1u;
		ready->version = data[8];
		ready->bundle = data[9] < 32u ? data[9] : 32u;
		ready->alt_credit_size = wifi_get16(data + 10) & 0xfffu;
	}
	return GTA4L_WIFI_OK;
}

int
gta4l_wifi_htc_parse_connect(const uint8_t *data, size_t length,
    uint16_t service, struct gta4l_wifi_htc_connect *connect)
{
	if (data == NULL || connect == NULL || length < 8u ||
	    wifi_get16(data) != GTA4L_WIFI_HTC_MSG_CONNECT_SERVICE_RESP ||
	    wifi_get16(data + 2) != service) {
		return GTA4L_WIFI_FORMAT;
	}
	memset(connect, 0, sizeof(*connect));
	connect->status = data[4];
	connect->endpoint = data[5];
	connect->max_len = wifi_get16(data + 6);
	return GTA4L_WIFI_OK;
}

size_t
gta4l_wifi_htc_build_connect(uint8_t *out, size_t capacity,
    uint16_t service, uint16_t total_credits)
{
	uint16_t flags;

	if (out == NULL || capacity < 8u) {
		return 0u;
	}
	memset(out, 0, 8u);
	out[0] = GTA4L_WIFI_HTC_MSG_CONNECT_SERVICE;
	out[2] = (uint8_t)service;
	out[3] = (uint8_t)(service >> 8);
	flags = (uint16_t)((service == GTA4L_WIFI_HTC_SERVICE_WMI ?
	    (uint8_t)total_credits : 0u) << 8);
	if (service != GTA4L_WIFI_HTC_SERVICE_WMI) {
		flags |= 1u << 3;
	}
	wifi_put16(out + 4, flags);
	return 8u;
}

size_t
gta4l_wifi_htc_build_setup_complete(uint8_t *out, size_t capacity)
{
	if (out == NULL || capacity < 12u) {
		return 0u;
	}
	memset(out, 0, 12u);
	out[0] = GTA4L_WIFI_HTC_MSG_SETUP_COMPLETE_EX;
	return 12u;
}

size_t
gta4l_wifi_htc_build_send(uint8_t *out, size_t capacity,
    uint8_t endpoint, uint8_t flags, uint8_t sequence,
    const uint8_t *payload, uint32_t bytes)
{
	if (out == NULL || capacity < GTA4L_WIFI_HTC_HEADER_BYTES + bytes ||
	    bytes > GTA4L_WIFI_HTC_MAX_TX_BYTES -
	    GTA4L_WIFI_HTC_HEADER_BYTES ||
	    (bytes != 0u && payload == NULL)) {
		return 0u;
	}
	out[0] = endpoint;
	out[1] = flags;
	wifi_put16(out + 2, (uint16_t)bytes);
	out[4] = 0u;
	out[5] = sequence;
	out[6] = 0u;
	out[7] = 0u;
	if (bytes != 0u) {
		memcpy(out + GTA4L_WIFI_HTC_HEADER_BYTES, payload, bytes);
	}
	return GTA4L_WIFI_HTC_HEADER_BYTES + bytes;
}

int
gta4l_wifi_htc_parse_rx(const uint8_t *data, size_t length,
    uint32_t endpoint_count, int32_t *credits,
    struct gta4l_wifi_htc_rx_info *info)
{
	uint32_t payload_bytes;
	uint32_t trailer = 0u;
	const uint8_t *record;
	uint32_t left;

	if (data == NULL || info == NULL ||
	    endpoint_count == 0u ||
	    endpoint_count > GTA4L_WIFI_HTC_MAX_ENDPOINTS ||
	    length < GTA4L_WIFI_HTC_HEADER_BYTES) {
		return GTA4L_WIFI_FORMAT;
	}
	memset(info, 0, sizeof(*info));
	info->endpoint = data[0];
	info->flags = data[1];
	info->length = wifi_get16(data + 2);
	if (info->endpoint >= endpoint_count ||
	    info->length > GTA4L_WIFI_HTC_MAX_RX_BYTES -
	    GTA4L_WIFI_HTC_HEADER_BYTES ||
	    length - GTA4L_WIFI_HTC_HEADER_BYTES < info->length) {
		return GTA4L_WIFI_FORMAT;
	}
	if ((info->flags & GTA4L_WIFI_HTC_FLAG_TRAILER) != 0u) {
		trailer = data[4];
		info->trailer = (uint16_t)trailer;
		if (trailer < 4u || trailer > info->length) {
			return GTA4L_WIFI_FORMAT;
		}
		record = data + GTA4L_WIFI_HTC_HEADER_BYTES +
		    info->length - trailer;
		left = trailer;
		while (left != 0u) {
			uint32_t record_length;

			if (left < 4u) {
				return GTA4L_WIFI_FORMAT;
			}
			record_length = record[1];
			if (record_length > left - 4u) {
				return GTA4L_WIFI_FORMAT;
			}
			if (record[0] == 1u && credits != NULL) {
				uint32_t k;

				for (k = 0u; k + 4u <= record_length;
				    k += 4u) {
					uint8_t eid = record[4u + k];
					uint8_t added = record[5u + k];

					if (eid >= endpoint_count) {
						break;
					}
					credits[eid] += added;
				}
			}
			left -= 4u + record_length;
			record += 4u + record_length;
		}
	}
	if (info->length <= trailer) {
		info->payload = data + GTA4L_WIFI_HTC_HEADER_BYTES;
		info->payload_length = 0u;
		return GTA4L_WIFI_OK;
	}
	payload_bytes = info->length - trailer;
	info->payload = data + GTA4L_WIFI_HTC_HEADER_BYTES;
	info->payload_length = payload_bytes;
	return GTA4L_WIFI_OK;
}

const uint8_t *
gta4l_wifi_wmi_tlv(const uint8_t *data, uint32_t length, uint16_t tag,
    unsigned int nth, uint16_t *out_length)
{
	uint32_t at = 0u;
	unsigned int seen = 0u;

	if (data == NULL) {
		return NULL;
	}
	while (at <= length && length - at >= 4u) {
		uint16_t tlv_length = wifi_get16(data + at);
		uint16_t tlv_tag = wifi_get16(data + at + 2u);
		uint32_t step;

		if ((uint32_t)tlv_length > length - at - 4u) {
			return NULL;
		}
		if (tlv_tag == tag && seen++ == nth) {
			if (out_length != NULL) {
				*out_length = tlv_length;
			}
			return data + at + 4u;
		}
		step = 4u + (((uint32_t)tlv_length + 3u) & ~3u);
		if (step > length - at) {
			break;
		}
		at += step;
	}
	return NULL;
}

int
gta4l_wifi_wmi_event_id(const uint8_t *data, size_t length, uint32_t *id,
    const uint8_t **payload, uint32_t *payload_length)
{
	if (data == NULL || id == NULL || length < 4u ||
	    length > UINT32_MAX) {
		return GTA4L_WIFI_FORMAT;
	}
	*id = wifi_get32(data) & 0x00ffffffu;
	if (payload != NULL) {
		*payload = data + 4u;
	}
	if (payload_length != NULL) {
		*payload_length = (uint32_t)length - 4u;
	}
	return GTA4L_WIFI_OK;
}

int
gta4l_wifi_wmi_parse_service_ready(const uint8_t *data, size_t length,
    struct gta4l_wifi_wmi_service_ready *ready)
{
	const uint8_t *ev;
	const uint8_t *reg;
	const uint8_t *mem = NULL;
	const uint8_t *svc;
	uint16_t ev_length = 0u;
	uint16_t reg_length = 0u;
	uint16_t mem_length = 0u;
	uint16_t svc_length = 0u;
	unsigned int nth;
	uint32_t requests;
	uint32_t i;

	if (data == NULL || ready == NULL || length > UINT32_MAX) {
		return GTA4L_WIFI_FORMAT;
	}
	memset(ready, 0, sizeof(*ready));
	ev = gta4l_wifi_wmi_tlv(data, (uint32_t)length,
	    GTA4L_WIFI_WMI_TLV_SERVICE_READY, 0u, &ev_length);
	reg = gta4l_wifi_wmi_tlv(data, (uint32_t)length,
	    GTA4L_WIFI_WMI_TLV_REG_CAPS, 0u, &reg_length);
	svc = gta4l_wifi_wmi_tlv(data, (uint32_t)length, 16u, 0u,
	    &svc_length);
	for (nth = 0u;; nth++) {
		uint16_t found_length = 0u;
		const uint8_t *found = gta4l_wifi_wmi_tlv(data,
		    (uint32_t)length, 18u, nth, &found_length);

		if (found == NULL) {
			break;
		}
		mem = found;
		mem_length = found_length;
	}
	if (ev == NULL || ev_length < 4u * 21u || reg == NULL ||
	    reg_length < 4u * 9u || mem == NULL || svc == NULL) {
		return GTA4L_WIFI_FORMAT;
	}
	ready->fw_build = wifi_get32(ev + 0);
	ready->abi_version = wifi_get32(ev + 4);
	ready->abi_minor = wifi_get32(ev + 8);
	ready->abi_valid = (wifi_get32(ev + 4) == GTA4L_WIFI_WMI_ABI_VER0 &&
	    wifi_get32(ev + 12) == GTA4L_WIFI_WMI_ABI_NS0 &&
	    wifi_get32(ev + 16) == GTA4L_WIFI_WMI_ABI_NS1 &&
	    wifi_get32(ev + 20) == 0u && wifi_get32(ev + 24) == 0u) ?
	    1u : 0u;
	ready->service_words = svc_length / 4u;
	ready->rx_full_reorder = (ready->service_words > 16u &&
	    ((wifi_get32(svc + 16u * 4u) >> 1) & 1u) != 0u) ? 1u : 0u;
	ready->regdomain = wifi_get32(reg + 0);
	ready->reg_2g_low = wifi_get32(reg + 20);
	ready->reg_2g_high = wifi_get32(reg + 24);
	ready->reg_5g_low = wifi_get32(reg + 28);
	ready->reg_5g_high = wifi_get32(reg + 32);
	requests = wifi_get32(ev + 72);
	ready->scan_channels = wifi_get32(ev + 76);
	ready->board_id = wifi_get32(ev + 80);
	ready->num_mem_requests = requests;
	if (requests > GTA4L_WIFI_WMI_MAX_MEM_REQUESTS) {
		return GTA4L_WIFI_BOUNDS;
	}
	for (i = 0u; i < requests; i++) {
		uint16_t request_length = 0u;
		const uint8_t *request = gta4l_wifi_wmi_tlv(mem,
		    mem_length, GTA4L_WIFI_WMI_TLV_MEM_REQ, i,
		    &request_length);
		uint32_t flags;
		uint32_t units;

		if (request == NULL || request_length < 16u) {
			return GTA4L_WIFI_FORMAT;
		}
		ready->requests[i].id = wifi_get32(request + 0);
		ready->requests[i].unit_size = wifi_get32(request + 4);
		flags = wifi_get32(request + 8);
		units = wifi_get32(request + 12);
		if ((flags & 4u) != 0u || (flags & 2u) != 0u) {
			units = 33u + 1u;
		} else if ((flags & 1u) != 0u) {
			units = 4u + 1u;
		}
		ready->requests[i].flags = flags;
		ready->requests[i].units = units;
	}
	return GTA4L_WIFI_OK;
}

int
gta4l_wifi_wmi_parse_service_available(const uint8_t *data, size_t length,
    int *ack_rssi, int *extend_address)
{
	uint16_t tlv_length;
	uint32_t count;
	uint32_t words;
	uint32_t word;
	uint32_t bit;
	const uint8_t *value;

	if (ack_rssi != NULL) {
		*ack_rssi = 0;
	}
	if (extend_address != NULL) {
		*extend_address = 0;
	}
	if (data == NULL || length < 16u) {
		return GTA4L_WIFI_FORMAT;
	}
	tlv_length = wifi_get16(data);
	if (tlv_length < 8u || 4u + (uint32_t)tlv_length > length) {
		return GTA4L_WIFI_FORMAT;
	}
	value = data + 4u;
	count = wifi_get32(value);
	words = (tlv_length - 4u) / 4u;
	if (count == 0u || words < 2u) {
		return GTA4L_WIFI_FORMAT;
	}
	word = 1u + (174u - 128u) / 32u;
	bit = (174u - 128u) % 32u;
	if ((174u - 128u) / 32u < count && word < words &&
	    ((wifi_get32(value + 4u * word) >> bit) & 1u) != 0u) {
		if (ack_rssi != NULL) {
			*ack_rssi = 1;
		}
	}
	word = 1u + (179u - 128u) / 32u;
	bit = (179u - 128u) % 32u;
	if ((179u - 128u) / 32u < count && word < words &&
	    ((wifi_get32(value + 4u * word) >> bit) & 1u) != 0u) {
		if (extend_address != NULL) {
			*extend_address = 1;
		}
	}
	return GTA4L_WIFI_OK;
}

static int
wifi_wmi_put_tlv(uint8_t *out, size_t capacity, size_t *at, uint16_t tag,
    uint16_t tlv_length)
{
	if (out == NULL || at == NULL || *at > capacity ||
	    capacity - *at < 4u) {
		return -1;
	}
	wifi_put16(out + *at, tlv_length);
	wifi_put16(out + *at + 2u, tag);
	*at += 4u;
	return 0;
}

static int
wifi_wmi_put_u32(uint8_t *out, size_t capacity, size_t *at, uint32_t value)
{
	if (out == NULL || at == NULL || *at > capacity ||
	    capacity - *at < 4u) {
		return -1;
	}
	wifi_put32(out + *at, value);
	*at += 4u;
	return 0;
}

size_t
gta4l_wifi_wmi_build_init(uint8_t *out, size_t capacity,
    const struct gta4l_wifi_wmi_mem_chunk *chunks, size_t chunk_count,
    int rx_full_reorder, int ack_rssi, int extend_address)
{
	static const uint32_t cfg[44] = {
		4u, 33u, 0u, 0u, 2u, 66u, 16u, 0x7u, 0x7u, 0x64u, 0x64u,
		0x64u, 0x28u, 1u, 4u, 4u, 4u, 8u, 0u, 0u, 0u, 0x400u, 2u,
		0u, 0u, 0u, 0u, 2u, 1056u, 2u, 1u, 0x20u, 2u, 5u, 0u, 6u,
		0u, 1u, 1u, 0u, 0u, 0u, 0u, 0u
	};
	size_t at = 0u;
	size_t i;

	if (out == NULL || chunk_count > GTA4L_WIFI_WMI_MAX_CHUNKS ||
	    (chunk_count != 0u && chunks == NULL)) {
		return 0u;
	}
	if (wifi_wmi_put_u32(out, capacity, &at,
	    GTA4L_WIFI_WMI_CMD_INIT) != 0 ||
	    wifi_wmi_put_tlv(out, capacity, &at,
	    GTA4L_WIFI_WMI_TLV_INIT_CMD, 28u) != 0 ||
	    wifi_wmi_put_u32(out, capacity, &at,
	    GTA4L_WIFI_WMI_ABI_VER0) != 0 ||
	    wifi_wmi_put_u32(out, capacity, &at,
	    GTA4L_WIFI_WMI_ABI_VER1) != 0 ||
	    wifi_wmi_put_u32(out, capacity, &at,
	    GTA4L_WIFI_WMI_ABI_NS0) != 0 ||
	    wifi_wmi_put_u32(out, capacity, &at,
	    GTA4L_WIFI_WMI_ABI_NS1) != 0 ||
	    wifi_wmi_put_u32(out, capacity, &at, 0u) != 0 ||
	    wifi_wmi_put_u32(out, capacity, &at, 0u) != 0) {
		return 0u;
	}
	/* Tag 74 length 28 encloses the 4+24 ABI words plus the count. */
	if (wifi_wmi_put_u32(out, capacity, &at,
	    (uint32_t)chunk_count) != 0 ||
	    wifi_wmi_put_tlv(out, capacity, &at,
	    GTA4L_WIFI_WMI_TLV_RESOURCE_CFG, 44u * 4u) != 0) {
		return 0u;
	}
	for (i = 0u; i < 44u; i++) {
		uint32_t value = cfg[i];

		if (i == 2u || i == 3u) {
			value = rx_full_reorder != 0u ? 4u : 0u;
		} else if (i == 43u) {
			value = (1u << 9) |
			    (ack_rssi != 0u ? (1u << 18) : 0u);
		}
		if (wifi_wmi_put_u32(out, capacity, &at, value) != 0) {
			return 0u;
		}
	}
	if (wifi_wmi_put_tlv(out, capacity, &at, 18u,
	    (uint16_t)(chunk_count * 20u)) != 0) {
		return 0u;
	}
	for (i = 0u; i < chunk_count; i++) {
		if (wifi_wmi_put_tlv(out, capacity, &at,
		    GTA4L_WIFI_WMI_TLV_MEM_CHUNK, 16u) != 0 ||
		    wifi_wmi_put_u32(out, capacity, &at,
		    chunks[i].id) != 0 ||
		    wifi_wmi_put_u32(out, capacity, &at,
		    chunks[i].iova) != 0 ||
		    wifi_wmi_put_u32(out, capacity, &at,
		    chunks[i].bytes) != 0 ||
		    wifi_wmi_put_u32(out, capacity, &at,
		    extend_address != 0 ? chunks[i].upper : 0u) != 0) {
			return 0u;
		}
	}
	return at;
}

size_t
gta4l_wifi_wmi_build_pdev_param(uint8_t *out, size_t capacity,
    uint32_t param_id, uint32_t value)
{
	size_t at = 0u;

	if (out == NULL ||
	    wifi_wmi_put_u32(out, capacity, &at,
	    GTA4L_WIFI_WMI_CMD_PDEV_SET_PARAM) != 0 ||
	    wifi_wmi_put_tlv(out, capacity, &at, 0x52u, 12u) != 0 ||
	    wifi_wmi_put_u32(out, capacity, &at, 0u) != 0 ||
	    wifi_wmi_put_u32(out, capacity, &at, param_id) != 0 ||
	    wifi_wmi_put_u32(out, capacity, &at, value) != 0) {
		return 0u;
	}
	return at;
}

size_t
gta4l_wifi_wmi_build_regdomain(uint8_t *out, size_t capacity)
{
	size_t at = 0u;

	if (out == NULL ||
	    wifi_wmi_put_u32(out, capacity, &at,
	    GTA4L_WIFI_WMI_CMD_PDEV_SET_REGDOMAIN) != 0 ||
	    wifi_wmi_put_tlv(out, capacity, &at, 0x51u, 24u) != 0 ||
	    wifi_wmi_put_u32(out, capacity, &at, 0u) != 0 ||
	    wifi_wmi_put_u32(out, capacity, &at, 0x6cu) != 0 ||
	    wifi_wmi_put_u32(out, capacity, &at, 0x6cu) != 0 ||
	    wifi_wmi_put_u32(out, capacity, &at, 0x6cu) != 0 ||
	    wifi_wmi_put_u32(out, capacity, &at, 0xffu) != 0 ||
	    wifi_wmi_put_u32(out, capacity, &at, 0xffu) != 0) {
		return 0u;
	}
	return at;
}

static const uint16_t wifi_wmi_channels[GTA4L_WIFI_WMI_CHANNELS] = {
	2412u, 2417u, 2422u, 2427u, 2432u, 2437u, 2442u, 2447u, 2452u,
	2457u, 2462u, 2467u, 2472u,
	5180u, 5200u, 5220u, 5240u, 5260u, 5280u, 5300u, 5320u,
	5500u, 5520u, 5540u, 5560u, 5580u, 5600u, 5620u, 5640u, 5660u,
	5680u, 5700u, 5720u,
	5745u, 5765u, 5785u, 5805u, 5825u
};

size_t
gta4l_wifi_wmi_build_scan_channel_list(uint8_t *out, size_t capacity)
{
	size_t at = 0u;
	uint32_t i;

	if (out == NULL ||
	    wifi_wmi_put_u32(out, capacity, &at,
	    GTA4L_WIFI_WMI_CMD_SCAN_CHAN_LIST) != 0 ||
	    wifi_wmi_put_tlv(out, capacity, &at, 0x4fu, 4u) != 0 ||
	    wifi_wmi_put_u32(out, capacity, &at,
	    GTA4L_WIFI_WMI_CHANNELS) != 0 ||
	    wifi_wmi_put_tlv(out, capacity, &at, 0x12u,
	    (uint16_t)(GTA4L_WIFI_WMI_CHANNELS * 28u)) != 0) {
		return 0u;
	}
	for (i = 0u; i < GTA4L_WIFI_WMI_CHANNELS; i++) {
		uint32_t mhz = wifi_wmi_channels[i];
		uint32_t flags = (mhz < 3000u ? 1u : 0u) |
		    (mhz > 2462u ? (1u << 7) : 0u) |
		    ((mhz >= 5260u && mhz <= 5720u) ? (1u << 10) : 0u) |
		    (1u << 11) | (1u << 12);

		if (wifi_wmi_put_tlv(out, capacity, &at, 0x50u, 24u) != 0 ||
		    wifi_wmi_put_u32(out, capacity, &at, mhz) != 0 ||
		    wifi_wmi_put_u32(out, capacity, &at, mhz) != 0 ||
		    wifi_wmi_put_u32(out, capacity, &at, 0u) != 0 ||
		    wifi_wmi_put_u32(out, capacity, &at, flags) != 0 ||
		    wifi_wmi_put_u32(out, capacity, &at,
		    (40u << 8) | (40u << 16)) != 0 ||
		    wifi_wmi_put_u32(out, capacity, &at,
		    6u | (40u << 8)) != 0) {
			return 0u;
		}
	}
	return at;
}

size_t
gta4l_wifi_wmi_build_vdev_create(uint8_t *out, size_t capacity,
    const uint8_t mac[6])
{
	size_t at = 0u;

	if (out == NULL || mac == NULL ||
	    wifi_wmi_put_u32(out, capacity, &at,
	    GTA4L_WIFI_WMI_CMD_VDEV_CREATE) != 0 ||
	    wifi_wmi_put_tlv(out, capacity, &at, 0x56u, 20u) != 0 ||
	    wifi_wmi_put_u32(out, capacity, &at, 0u) != 0 ||
	    wifi_wmi_put_u32(out, capacity, &at, 2u) != 0 ||
	    wifi_wmi_put_u32(out, capacity, &at, 0u) != 0 ||
	    at > capacity || capacity - at < 8u) {
		return 0u;
	}
	memcpy(out + at, mac, 6u);
	out[at + 6u] = 0u;
	out[at + 7u] = 0u;
	at += 8u;
	return at;
}

size_t
gta4l_wifi_wmi_build_start_scan(uint8_t *out, size_t capacity,
    uint32_t scan_id)
{
	static const uint32_t words[21] = {
		0xa000u, 0xa001u, 0u, 1u, 0x11fu, 50u, 150u, 50u, 500u,
		0u, 0u, 0u, 20000u, 5u, 0x01u | 0x10u | 0x20u, 0u,
		GTA4L_WIFI_WMI_CHANNELS, 1u, 0u, 0u, 3u
	};
	size_t at = 0u;
	uint32_t i;

	if (out == NULL ||
	    wifi_wmi_put_u32(out, capacity, &at,
	    GTA4L_WIFI_WMI_CMD_START_SCAN) != 0 ||
	    wifi_wmi_put_tlv(out, capacity, &at, 0x4du, 100u) != 0) {
		return 0u;
	}
	for (i = 0u; i < 21u; i++) {
		uint32_t value = words[i];

		if (i == 0u) {
			value = 0xa000u | (scan_id & 0xfffu);
		}
		if (wifi_wmi_put_u32(out, capacity, &at, value) != 0) {
			return 0u;
		}
	}
	if (at > capacity || capacity - at < 16u) {
		return 0u;
	}
	memset(out + at, 0, 16u);
	at += 16u;
	if (wifi_wmi_put_tlv(out, capacity, &at, 0x10u,
	    (uint16_t)(GTA4L_WIFI_WMI_CHANNELS * 4u)) != 0) {
		return 0u;
	}
	for (i = 0u; i < GTA4L_WIFI_WMI_CHANNELS; i++) {
		if (wifi_wmi_put_u32(out, capacity, &at,
		    wifi_wmi_channels[i]) != 0) {
			return 0u;
		}
	}
	if (wifi_wmi_put_tlv(out, capacity, &at, 0x13u, 0u) != 0 ||
	    wifi_wmi_put_tlv(out, capacity, &at, 0x13u, 8u) != 0 ||
	    at > capacity || capacity - at < 8u) {
		return 0u;
	}
	memset(out + at, 0xff, 6u);
	out[at + 6u] = 0u;
	out[at + 7u] = 0u;
	at += 8u;
	if (wifi_wmi_put_tlv(out, capacity, &at, 0x11u, 0u) != 0) {
		return 0u;
	}
	return at;
}

int
gta4l_wifi_wmi_parse_ready(const uint8_t *data, size_t length,
    struct gta4l_wifi_wmi_ready_event *ready)
{
	const uint8_t *event;
	uint16_t event_length = 0u;

	if (data == NULL || ready == NULL || length > UINT32_MAX) {
		return GTA4L_WIFI_FORMAT;
	}
	event = gta4l_wifi_wmi_tlv(data, (uint32_t)length,
	    GTA4L_WIFI_WMI_TLV_READY, 0u, &event_length);
	if (event == NULL || event_length < 36u) {
		return GTA4L_WIFI_FORMAT;
	}
	memset(ready, 0, sizeof(*ready));
	ready->sw_version = wifi_get32(event + 0);
	ready->abi_version = wifi_get32(event + 4);
	ready->status = wifi_get32(event + 32);
	return GTA4L_WIFI_OK;
}

int
gta4l_wifi_wmi_parse_scan_event(const uint8_t *data, size_t length,
    struct gta4l_wifi_wmi_scan_event *event)
{
	const uint8_t *value;
	uint16_t value_length = 0u;

	if (data == NULL || event == NULL || length > UINT32_MAX) {
		return GTA4L_WIFI_FORMAT;
	}
	value = gta4l_wifi_wmi_tlv(data, (uint32_t)length, 0x24u, 0u,
	    &value_length);
	if (value == NULL || value_length < 24u) {
		return GTA4L_WIFI_FORMAT;
	}
	memset(event, 0, sizeof(*event));
	event->type = wifi_get32(value + 0);
	event->reason = wifi_get32(value + 4);
	event->mhz = wifi_get32(value + 8);
	return GTA4L_WIFI_OK;
}

int
gta4l_wifi_wmi_parse_chan_info(const uint8_t *data, size_t length,
    struct gta4l_wifi_wmi_chan_info *info)
{
	const uint8_t *value;
	uint16_t value_length = 0u;

	if (data == NULL || info == NULL || length > UINT32_MAX) {
		return GTA4L_WIFI_FORMAT;
	}
	value = gta4l_wifi_wmi_tlv(data, (uint32_t)length, 0x26u, 0u,
	    &value_length);
	if (value == NULL || value_length < 24u) {
		return GTA4L_WIFI_FORMAT;
	}
	memset(info, 0, sizeof(*info));
	info->noise = (int32_t)wifi_get32(value + 12);
	info->clear = wifi_get32(value + 16);
	info->cycles = wifi_get32(value + 20);
	return GTA4L_WIFI_OK;
}

int
gta4l_wifi_wmi_parse_mgmt_rx(const uint8_t *data, size_t length,
    struct gta4l_wifi_wmi_mgmt_rx *info)
{
	const uint8_t *header;
	const uint8_t *frame;
	uint16_t header_length = 0u;
	uint16_t frame_length = 0u;
	uint32_t declared;

	if (data == NULL || info == NULL || length > UINT32_MAX) {
		return GTA4L_WIFI_FORMAT;
	}
	header = gta4l_wifi_wmi_tlv(data, (uint32_t)length, 0x2cu, 0u,
	    &header_length);
	frame = gta4l_wifi_wmi_tlv(data, (uint32_t)length, 0x11u, 0u,
	    &frame_length);
	if (header == NULL || header_length < 24u || frame == NULL ||
	    frame_length < 24u) {
		return GTA4L_WIFI_FORMAT;
	}
	memset(info, 0, sizeof(*info));
	info->channel = wifi_get32(header + 0);
	info->snr = wifi_get32(header + 4);
	info->frame_length = wifi_get32(header + 16);
	info->status = wifi_get32(header + 20);
	declared = info->frame_length < frame_length ? info->frame_length :
	    frame_length;
	info->frame = frame;
	info->frame_bytes = declared;
	info->frame_type = frame[0] & 0xfcu;
	if (declared >= 22u) {
		info->bssid = frame + 16u;
	}
	if (declared >= 36u) {
		info->beacon_interval = wifi_get16(frame + 32u);
		info->capability = wifi_get16(frame + 34u);
	}
	return GTA4L_WIFI_OK;
}

size_t
gta4l_wifi_htt_build_version(uint8_t *out, size_t capacity)
{
	if (out == NULL || capacity < 4u) {
		return 0u;
	}
	memset(out, 0, 4u);
	return 4u;
}

size_t
gta4l_wifi_htt_build_frag_bank(uint8_t *out, size_t capacity,
    uint32_t frag_iova)
{
	uint16_t last = (uint16_t)(GTA4L_WIFI_HTT_FRAG_DESCRIPTORS - 1u);

	if (out == NULL || capacity < 64u) {
		return 0u;
	}
	memset(out, 0, 64u);
	out[0] = 6u;
	out[2] = 1u;
	out[3] = GTA4L_WIFI_HTT_FRAG_DESC_BYTES;
	wifi_put64(out + 4u, frag_iova);
	wifi_put16(out + 4u + 32u + 2u, last);
	out[4u + 32u + 16u + 8u] = 1u;
	return 64u;
}

size_t
gta4l_wifi_htt_build_rx_ring(uint8_t *out, size_t capacity,
    uint32_t index_iova, uint32_t ring_iova)
{
	static const uint16_t offsets[10] = {
		74u, 90u, 27u, 37u, 4u, 26u, 7u, 12u, 1u, 2u
	};
	uint16_t values[4];
	size_t i;

	if (out == NULL || capacity < 48u) {
		return 0u;
	}
	memset(out, 0, 48u);
	out[0] = 2u;
	out[1] = 1u;
	wifi_put64(out + 4u, index_iova);
	wifi_put64(out + 12u, ring_iova);
	values[0] = GTA4L_WIFI_HTT_RX_RING_ENTRIES;
	values[1] = GTA4L_WIFI_HTT_RX_BUFFER_BYTES;
	values[2] = 0xffffu;
	values[3] = GTA4L_WIFI_HTT_RX_RING_FILL;
	for (i = 0u; i < 4u; i++) {
		wifi_put16(out + 20u + i * 2u, values[i]);
	}
	for (i = 0u; i < 10u; i++) {
		wifi_put16(out + 28u + i * 2u, offsets[i]);
	}
	return 48u;
}

size_t
gta4l_wifi_htt_build_aggr(uint8_t *out, size_t capacity)
{
	if (out == NULL || capacity < 4u) {
		return 0u;
	}
	memset(out, 0, 4u);
	out[0] = 5u;
	out[1] = 64u;
	out[2] = 3u;
	return 4u;
}

int
gta4l_wifi_htt_rx_ring_fill(uint8_t *ring, uint8_t *index,
    uint32_t ring_entries, uint32_t fill, uint32_t buffer_iova,
    uint32_t buffer_bytes)
{
	uint32_t i;

	if (ring == NULL || index == NULL || ring_entries == 0u ||
	    fill > ring_entries || buffer_bytes == 0u ||
	    (uint64_t)fill * buffer_bytes > UINT32_MAX ||
	    buffer_iova > UINT32_MAX - fill * buffer_bytes) {
		return GTA4L_WIFI_FORMAT;
	}
	memset(ring, 0, (size_t)ring_entries * 8u);
	for (i = 0u; i < fill; i++) {
		uint64_t address = (uint64_t)buffer_iova +
		    (uint64_t)i * buffer_bytes;

		wifi_put64(ring + (size_t)i * 8u, address);
	}
	wifi_put32(index, fill);
	return GTA4L_WIFI_OK;
}

int
gta4l_wifi_htt_parse_version(const uint8_t *data, size_t length,
    uint8_t *major, uint8_t *minor)
{
	if (data == NULL || major == NULL || minor == NULL ||
	    length < 3u) {
		return GTA4L_WIFI_FORMAT;
	}
	if (data[0] != GTA4L_WIFI_HTT_MSG_VERSION) {
		return GTA4L_WIFI_UNSUPPORTED;
	}
	*minor = data[1];
	*major = data[2];
	return GTA4L_WIFI_OK;
}
