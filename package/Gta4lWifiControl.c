/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Allocation-free org.unixnu.wifi.control wire codec and bounded
 * socket-to-worker control broker for gta4l Wi-Fi.
 *
 * Adapted from UniXNU Ath12kWifi nw_control_wire.c / nw_control.c
 * (BSD-2-Clause-Patent). Control work never runs on a socket callback
 * thread; payloads are wiped before free so passphrases, keys and EAPOL
 * frames do not linger in memory.
 */
#include "Gta4lWifiControl.h"
#include <string.h>

/* ---- Wire codec ---- */

static uint16_t
ctl_read16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t
ctl_read32(const uint8_t *p)
{
	return (uint32_t)ctl_read16(p) | ((uint32_t)ctl_read16(p + 2) << 16);
}

static uint64_t
ctl_read64(const uint8_t *p)
{
	return (uint64_t)ctl_read32(p) | ((uint64_t)ctl_read32(p + 4) << 32);
}

static void
ctl_write16(uint8_t *p, uint16_t value)
{
	p[0] = (uint8_t)value;
	p[1] = (uint8_t)(value >> 8);
}

static void
ctl_write32(uint8_t *p, uint32_t value)
{
	ctl_write16(p, (uint16_t)value);
	ctl_write16(p + 2, (uint16_t)(value >> 16));
}

static void
ctl_write64(uint8_t *p, uint64_t value)
{
	ctl_write32(p, (uint32_t)value);
	ctl_write32(p + 4, (uint32_t)(value >> 32));
}

static int
ctl_operation_valid(unsigned kind, unsigned operation)
{
	if (kind == NW_CONTROL_EVENT) {
		return operation >= NW_CONTROL_READY &&
		    operation < NW_CONTROL_EVENT_MAX;
	}
	return (kind == NW_CONTROL_REQUEST || kind == NW_CONTROL_REPLY) &&
	    operation >= NW_CONTROL_INFO && operation < NW_CONTROL_COMMAND_MAX;
}

int
nw_control_begin(struct nw_control_builder *builder, void *buffer,
    size_t capacity, unsigned kind, unsigned operation, uint32_t sequence,
    uint64_t session, uint64_t generation, int status)
{
	uint8_t *p;

	if (!builder || !buffer || capacity < NW_CONTROL_HEADER_SIZE ||
	    !ctl_operation_valid(kind, operation) || status < 0 ||
	    status >= NW_CONTROL_STATUS_MAX ||
	    (kind == NW_CONTROL_REQUEST && status)) {
		return NW_CONTROL_CODEC_INVALID;
	}
	p = (uint8_t *)buffer;
	ctl_write32(p, NW_CONTROL_MAGIC);
	ctl_write16(p + 4, NW_CONTROL_VERSION);
	ctl_write16(p + 6, (uint16_t)kind);
	ctl_write16(p + 8, (uint16_t)operation);
	ctl_write16(p + 10, 0);
	ctl_write32(p + 12, sequence);
	ctl_write32(p + 16, NW_CONTROL_HEADER_SIZE);
	ctl_write32(p + 20, (uint32_t)status);
	ctl_write64(p + 24, session);
	ctl_write64(p + 32, generation);
	builder->bytes = p;
	builder->length = NW_CONTROL_HEADER_SIZE;
	builder->capacity = capacity > NW_CONTROL_MAX_MESSAGE ?
	    NW_CONTROL_MAX_MESSAGE : capacity;
	builder->attributes = 0;
	return 0;
}

int
nw_control_put(struct nw_control_builder *builder, unsigned attribute,
    const void *bytes, size_t length)
{
	uint64_t mask;
	size_t size;
	uint8_t *p;

	if (!builder || !builder->bytes || attribute == 0 ||
	    attribute >= NW_CONTROL_ATTR_COUNT || (!bytes && length) ||
	    builder->length < NW_CONTROL_HEADER_SIZE ||
	    builder->length > builder->capacity ||
	    length > 0xffffu - 4u) {
		return NW_CONTROL_CODEC_INVALID;
	}
	mask = (uint64_t)1 << attribute;
	if (builder->attributes & mask) {
		return NW_CONTROL_CODEC_DUPLICATE;
	}
	size = (length + 7u) & ~(size_t)3u;
	if (size > builder->capacity - builder->length) {
		return NW_CONTROL_CODEC_FULL;
	}
	p = builder->bytes + builder->length;
	ctl_write16(p, (uint16_t)attribute);
	ctl_write16(p + 2, (uint16_t)(length + 4u));
	if (length) {
		memcpy(p + 4, bytes, length);
	}
	memset(p + 4 + length, 0, size - 4u - length);
	builder->length += size;
	builder->attributes |= mask;
	ctl_write32(builder->bytes + 16, (uint32_t)builder->length);
	return 0;
}

int
nw_control_decode(const void *bytes, size_t length,
    struct nw_control_view *view)
{
	const uint8_t *p;
	struct nw_control_view parsed;
	size_t offset;

	if (!bytes || !view || length < NW_CONTROL_HEADER_SIZE ||
	    length > NW_CONTROL_MAX_MESSAGE || (length & 3u)) {
		return NW_CONTROL_CODEC_INVALID;
	}
	p = (const uint8_t *)bytes;
	if (ctl_read32(p) != NW_CONTROL_MAGIC) {
		return NW_CONTROL_CODEC_INVALID;
	}
	if (ctl_read16(p + 4) != NW_CONTROL_VERSION) {
		return NW_CONTROL_CODEC_VERSION;
	}
	memset(&parsed, 0, sizeof(parsed));
	parsed.bytes = p;
	parsed.header.magic = NW_CONTROL_MAGIC;
	parsed.header.version = NW_CONTROL_VERSION;
	parsed.header.kind = ctl_read16(p + 6);
	parsed.header.operation = ctl_read16(p + 8);
	parsed.header.reserved = ctl_read16(p + 10);
	parsed.header.sequence = ctl_read32(p + 12);
	parsed.header.length = ctl_read32(p + 16);
	parsed.header.status = (int32_t)ctl_read32(p + 20);
	parsed.header.session = ctl_read64(p + 24);
	parsed.header.generation = ctl_read64(p + 32);
	if (parsed.header.reserved || parsed.header.length != length ||
	    parsed.header.status < 0 ||
	    parsed.header.status >= NW_CONTROL_STATUS_MAX ||
	    (parsed.header.kind == NW_CONTROL_REQUEST &&
	    parsed.header.status) ||
	    !ctl_operation_valid(parsed.header.kind, parsed.header.operation)) {
		return NW_CONTROL_CODEC_INVALID;
	}
	for (offset = NW_CONTROL_HEADER_SIZE; offset < length;) {
		unsigned attribute, size;
		uint64_t mask;
		size_t padded, i;

		if (length - offset < 4u) {
			return NW_CONTROL_CODEC_INVALID;
		}
		attribute = ctl_read16(p + offset);
		size = ctl_read16(p + offset + 2);
		if (!attribute || attribute >= NW_CONTROL_ATTR_COUNT ||
		    size < 4u || size > length - offset) {
			return NW_CONTROL_CODEC_INVALID;
		}
		mask = (uint64_t)1 << attribute;
		if (parsed.attributes & mask) {
			return NW_CONTROL_CODEC_DUPLICATE;
		}
		parsed.attributes |= mask;
		padded = (size + 3u) & ~(size_t)3u;
		if (padded > length - offset) {
			return NW_CONTROL_CODEC_INVALID;
		}
		for (i = size; i < padded; i++) {
			if (p[offset + i]) {
				return NW_CONTROL_CODEC_INVALID;
			}
		}
		offset += padded;
	}
	*view = parsed;
	return 0;
}

const void *
nw_control_get(const struct nw_control_view *view, unsigned attribute,
    size_t *length)
{
	size_t offset;

	if (length) {
		*length = 0;
	}
	if (!view || !attribute || attribute >= NW_CONTROL_ATTR_COUNT ||
	    !(view->attributes & ((uint64_t)1 << attribute))) {
		return NULL;
	}
	for (offset = NW_CONTROL_HEADER_SIZE; offset < view->header.length;) {
		unsigned type = ctl_read16(view->bytes + offset);
		unsigned size = ctl_read16(view->bytes + offset + 2);

		if (type == attribute) {
			if (length) {
				*length = size - 4u;
			}
			return view->bytes + offset + 4u;
		}
		offset += (size + 3u) & ~(size_t)3u;
	}
	return NULL;
}

void
nw_control_clear(void *bytes, size_t length)
{
	volatile uint8_t *p = (volatile uint8_t *)bytes;

	while (length--) {
		*p++ = 0;
	}
}

int
nw_control_put_u32(struct nw_control_builder *builder, unsigned attribute,
    uint32_t value)
{
	uint8_t bytes[4];

	ctl_write32(bytes, value);
	return nw_control_put(builder, attribute, bytes, sizeof(bytes));
}

int
nw_control_put_u64(struct nw_control_builder *builder, unsigned attribute,
    uint64_t value)
{
	uint8_t bytes[8];

	ctl_write64(bytes, value);
	return nw_control_put(builder, attribute, bytes, sizeof(bytes));
}

int
nw_control_get_u32(const struct nw_control_view *view, unsigned attribute,
    uint32_t *value)
{
	size_t length = 0;
	const uint8_t *bytes = (const uint8_t *)nw_control_get(view, attribute,
	    &length);

	if (!bytes || length != 4u || !value) {
		return NW_CONTROL_CODEC_INVALID;
	}
	*value = ctl_read32(bytes);
	return 0;
}

int
nw_control_get_u64(const struct nw_control_view *view, unsigned attribute,
    uint64_t *value)
{
	size_t length = 0;
	const uint8_t *bytes = (const uint8_t *)nw_control_get(view, attribute,
	    &length);

	if (!bytes || length != 8u || !value) {
		return NW_CONTROL_CODEC_INVALID;
	}
	*value = ctl_read64(bytes);
	return 0;
}

void
nw_control_reply_state(struct nw_control_builder *builder, uint64_t generation,
    int status)
{
	if (!builder || !builder->bytes ||
	    builder->capacity < NW_CONTROL_HEADER_SIZE) {
		return;
	}
	ctl_write32(builder->bytes + 20, (uint32_t)status);
	ctl_write64(builder->bytes + 32, generation);
}

/* ---- Bounded single-client broker ---- */

enum ctl_item_kind {
	CTL_ITEM_OPEN = 1,
	CTL_ITEM_CLOSE,
	CTL_ITEM_REQUEST,
	CTL_ITEM_SEND
};

struct ctl_client;

struct ctl_item {
	struct ctl_item *next;
	struct ctl_client *owner;
	uint64_t session;
	size_t length;
	size_t capacity;
	enum ctl_item_kind kind;
};

struct ctl_client {
	uint64_t session;
	int activated;
	struct ctl_item open;
	struct ctl_item close;
};

#define CTL_RX_LIMIT   (256u * 1024u)
#define CTL_TX_LIMIT   (512u * 1024u)
#define CTL_ITEM_LIMIT 128u

static struct gta4l_wifi_ctl_platform g_plat;
static struct gta4l_wifi_ctl_transport g_transport;
static struct gta4l_wifi_ctl_dispatch g_dispatch;
static struct gta4l_wifi_ctl_stats g_stats;
static struct ctl_item *g_rx_head, *g_rx_tail;
static struct ctl_item *g_tx_head, *g_tx_tail;
static struct ctl_client *g_client;
static uint64_t g_next_session;
static uint64_t g_writable_epoch;
static int g_initialized;
static int g_bound;
static int g_tx_ready;

static void
ctl_lock(void)
{
	if (g_plat.lock) {
		g_plat.lock(g_plat.context);
	}
}

static void
ctl_unlock(void)
{
	if (g_plat.unlock) {
		g_plat.unlock(g_plat.context);
	}
}

static void
ctl_wake(void)
{
	if (g_transport.wake) {
		g_transport.wake(g_transport.context);
	}
}

static uint8_t *
ctl_item_bytes(struct ctl_item *item)
{
	return (uint8_t *)(item + 1);
}

static void
ctl_push(struct ctl_item **head, struct ctl_item **tail, struct ctl_item *item)
{
	item->next = NULL;
	if (*tail) {
		(*tail)->next = item;
	} else {
		*head = item;
	}
	*tail = item;
}

static struct ctl_item *
ctl_pop(struct ctl_item **head, struct ctl_item **tail)
{
	struct ctl_item *item = *head;

	if (!item) {
		return NULL;
	}
	*head = item->next;
	if (!*head) {
		*tail = NULL;
	}
	item->next = NULL;
	return item;
}

static void
ctl_release_message(struct ctl_item *item)
{
	size_t total;

	if (!item) {
		return;
	}
	total = sizeof(*item) + item->capacity;
	nw_control_clear(ctl_item_bytes(item), item->capacity);
	if (g_plat.free) {
		g_plat.free(g_plat.context, item, total);
	}
}

static struct ctl_item *
ctl_new_message(enum ctl_item_kind kind, uint64_t session, size_t capacity)
{
	struct ctl_item *item;

	if (!g_plat.alloc) {
		return NULL;
	}
	item = (struct ctl_item *)g_plat.alloc(g_plat.context,
	    sizeof(*item) + capacity);
	if (!item) {
		return NULL;
	}
	memset(item, 0, sizeof(*item));
	item->kind = kind;
	item->session = session;
	item->capacity = capacity;
	return item;
}

static int
ctl_active(uint64_t session)
{
	int ok;

	ctl_lock();
	ok = g_bound && g_client && g_client->session == session;
	ctl_unlock();
	return ok;
}

static void
ctl_detach_locked(uint64_t session)
{
	struct ctl_client *closed;

	if (!g_client || g_client->session != session) {
		return;
	}
	closed = g_client;
	g_client = NULL;
	g_stats.disconnections++;
	ctl_push(&g_rx_head, &g_rx_tail, &closed->close);
	g_stats.rx_items++;
}

static int
ctl_enqueue_send(struct ctl_item *item)
{
	ctl_lock();
	if (!g_bound || !g_client || g_client->session != item->session) {
		ctl_unlock();
		ctl_release_message(item);
		return NW_CONTROL_NOT_READY;
	}
	if (g_stats.tx_items >= CTL_ITEM_LIMIT ||
	    item->capacity > CTL_TX_LIMIT - g_stats.tx_bytes) {
		g_stats.tx_full++;
		ctl_detach_locked(item->session);
		ctl_unlock();
		ctl_release_message(item);
		ctl_wake();
		return NW_CONTROL_NO_MEMORY;
	}
	ctl_push(&g_tx_head, &g_tx_tail, item);
	g_stats.tx_items++;
	g_stats.tx_bytes += item->capacity;
	ctl_unlock();
	ctl_wake();
	return NW_CONTROL_OK;
}

static void
ctl_flush_send(void)
{
	unsigned budget;

	for (budget = 0; budget < 64u; budget++) {
		struct ctl_item *item;
		uint64_t epoch;
		int do_send;
		int result;

		ctl_lock();
		item = g_tx_head;
		epoch = g_writable_epoch;
		do_send = item != NULL && g_bound && g_client != NULL &&
		    g_client->session == item->session;
		if (!item || (do_send && !g_tx_ready)) {
			ctl_unlock();
			return;
		}
		ctl_unlock();

		result = do_send ?
		    g_transport.send(g_transport.context, item->session,
		    ctl_item_bytes(item), item->length) :
		    NW_CONTROL_SEND_CLOSED;

		ctl_lock();
		if (result == NW_CONTROL_SEND_AGAIN) {
			g_stats.send_retries++;
			if (epoch == g_writable_epoch) {
				g_tx_ready = 0;
			}
			ctl_unlock();
			return;
		}
		(void)ctl_pop(&g_tx_head, &g_tx_tail);
		g_stats.tx_items--;
		g_stats.tx_bytes -= item->capacity;
		if (do_send && result != NW_CONTROL_SEND_OK) {
			ctl_detach_locked(item->session);
		}
		ctl_unlock();
		ctl_release_message(item);
	}
}

static void
ctl_run_request(struct ctl_item *item)
{
	struct nw_control_view view, output;
	size_t capacity;
	struct ctl_item *reply;
	struct nw_control_builder builder;
	int status;

	if (!ctl_active(item->session)) {
		return;
	}
	if (nw_control_decode(ctl_item_bytes(item), item->length, &view) != 0) {
		return;
	}
	capacity = (view.header.operation == NW_CONTROL_INFO ||
	    view.header.operation == NW_CONTROL_GET_BSS ||
	    view.header.operation == NW_CONTROL_GET_CHANNELS) ? 8192u : 512u;
	reply = ctl_new_message(CTL_ITEM_SEND, item->session, capacity);
	if (!reply) {
		gta4l_wifi_ctl_detach(item->session);
		return;
	}
	if (nw_control_begin(&builder, ctl_item_bytes(reply), capacity,
	    NW_CONTROL_REPLY, view.header.operation, view.header.sequence,
	    item->session, view.header.generation, NW_CONTROL_OK) != 0) {
		ctl_release_message(reply);
		return;
	}
	ctl_lock();
	g_stats.last_operation = view.header.operation;
	g_stats.last_status = NW_CONTROL_BUSY;
	ctl_unlock();

	status = g_dispatch.request(g_dispatch.context, item->session,
	    &view, &builder);
	if (status < 0 || status >= NW_CONTROL_STATUS_MAX) {
		status = NW_CONTROL_DRIVER_FAILED;
	}

	ctl_lock();
	g_stats.last_status = (uint32_t)status;
	ctl_unlock();

	if (nw_control_decode(builder.bytes, builder.length, &output) != 0) {
		status = NW_CONTROL_DRIVER_FAILED;
		output.header.generation = view.header.generation;
	}
	if (status != NW_CONTROL_OK) {
		(void)nw_control_begin(&builder, ctl_item_bytes(reply),
		    capacity, NW_CONTROL_REPLY, view.header.operation,
		    view.header.sequence, item->session,
		    output.header.generation, status);
	}
	reply->length = builder.length;

	ctl_lock();
	g_stats.dispatched++;
	g_stats.replies++;
	ctl_unlock();
	(void)ctl_enqueue_send(reply);
}

void
gta4l_wifi_ctl_init(const struct gta4l_wifi_ctl_platform *plat)
{
	memset(&g_plat, 0, sizeof(g_plat));
	memset(&g_transport, 0, sizeof(g_transport));
	memset(&g_dispatch, 0, sizeof(g_dispatch));
	memset(&g_stats, 0, sizeof(g_stats));
	g_rx_head = g_rx_tail = NULL;
	g_tx_head = g_tx_tail = NULL;
	g_client = NULL;
	g_next_session = 0;
	g_writable_epoch = 0;
	g_bound = 0;
	g_tx_ready = 1;
	if (plat) {
		g_plat = *plat;
		g_initialized = (g_plat.alloc != NULL && g_plat.free != NULL);
	} else {
		g_initialized = 0;
	}
}

int
gta4l_wifi_ctl_transport_set(const struct gta4l_wifi_ctl_transport *ops)
{
	if (!g_initialized || !ops || !ops->send) {
		return NW_CONTROL_INVALID;
	}
	ctl_lock();
	if (g_bound || g_client) {
		ctl_unlock();
		return NW_CONTROL_BUSY;
	}
	g_transport = *ops;
	ctl_unlock();
	return NW_CONTROL_OK;
}

int
gta4l_wifi_ctl_bind(const struct gta4l_wifi_ctl_dispatch *ops)
{
	if (!g_initialized || !ops || !ops->request) {
		return NW_CONTROL_INVALID;
	}
	ctl_lock();
	if (g_bound) {
		ctl_unlock();
		return NW_CONTROL_BUSY;
	}
	if (!g_transport.send) {
		ctl_unlock();
		return NW_CONTROL_NOT_READY;
	}
	g_dispatch = *ops;
	g_tx_ready = 1;
	g_bound = 1;
	ctl_unlock();
	return NW_CONTROL_OK;
}

int
gta4l_wifi_ctl_attach(uint64_t *session)
{
	struct ctl_client *created;
	int ready;

	if (!session || !g_initialized) {
		return NW_CONTROL_INVALID;
	}
	ctl_lock();
	ready = g_bound;
	ctl_unlock();
	if (!ready) {
		return NW_CONTROL_NOT_READY;
	}
	created = (struct ctl_client *)g_plat.alloc(g_plat.context,
	    sizeof(*created));
	if (!created) {
		return NW_CONTROL_NO_MEMORY;
	}
	memset(created, 0, sizeof(*created));

	ctl_lock();
	if (!g_bound || g_client || g_stats.rx_items >= CTL_ITEM_LIMIT - 1u) {
		int result = g_bound ? NW_CONTROL_BUSY : NW_CONTROL_NOT_READY;

		ctl_unlock();
		g_plat.free(g_plat.context, created, sizeof(*created));
		return result;
	}
	if (!++g_next_session) {
		g_next_session++;
	}
	created->session = g_next_session;
	created->open.kind = CTL_ITEM_OPEN;
	created->open.session = g_next_session;
	created->open.owner = created;
	created->close.kind = CTL_ITEM_CLOSE;
	created->close.session = g_next_session;
	created->close.owner = created;
	g_client = created;
	g_stats.connections++;
	g_tx_ready = 1;
	*session = g_next_session;
	ctl_unlock();
	return NW_CONTROL_OK;
}

void
gta4l_wifi_ctl_detach(uint64_t session)
{
	if (!g_initialized) {
		return;
	}
	ctl_lock();
	ctl_detach_locked(session);
	ctl_unlock();
	ctl_wake();
}

int
gta4l_wifi_ctl_receive(uint64_t session, size_t length,
    int (*reader)(void *context, void *dst, size_t length), void *context)
{
	struct ctl_item *item;
	struct nw_control_view view;
	unsigned extra;

	if (!g_initialized || !reader || length < NW_CONTROL_HEADER_SIZE ||
	    length > NW_CONTROL_MAX_MESSAGE) {
		return NW_CONTROL_INVALID;
	}
	if (!ctl_active(session)) {
		return NW_CONTROL_NOT_READY;
	}
	item = ctl_new_message(CTL_ITEM_REQUEST, session, length);
	if (!item) {
		return NW_CONTROL_NO_MEMORY;
	}
	item->length = length;
	if (reader(context, ctl_item_bytes(item), length) != 0 ||
	    nw_control_decode(ctl_item_bytes(item), length, &view) != 0 ||
	    view.header.kind != NW_CONTROL_REQUEST) {
		ctl_lock();
		g_stats.malformed++;
		ctl_unlock();
		ctl_release_message(item);
		return NW_CONTROL_INVALID;
	}
	if (view.header.session != session) {
		ctl_lock();
		g_stats.stale_sessions++;
		ctl_unlock();
		ctl_release_message(item);
		return NW_CONTROL_STALE;
	}

	ctl_lock();
	if (!g_bound || !g_client || g_client->session != session) {
		ctl_unlock();
		ctl_release_message(item);
		return NW_CONTROL_NOT_READY;
	}
	extra = g_client->activated ? 1u : 2u;
	if (g_stats.rx_items + extra >= CTL_ITEM_LIMIT ||
	    length > CTL_RX_LIMIT - g_stats.rx_bytes) {
		g_stats.rx_full++;
		ctl_unlock();
		ctl_release_message(item);
		return NW_CONTROL_BUSY;
	}
	if (!g_client->activated) {
		g_client->activated = 1;
		ctl_push(&g_rx_head, &g_rx_tail, &g_client->open);
		g_stats.rx_items++;
	}
	ctl_push(&g_rx_head, &g_rx_tail, item);
	g_stats.rx_items++;
	g_stats.rx_bytes += length;
	g_stats.accepted++;
	ctl_unlock();
	ctl_wake();
	return NW_CONTROL_OK;
}

void
gta4l_wifi_ctl_writable(uint64_t session)
{
	if (!g_initialized) {
		return;
	}
	ctl_lock();
	if (g_client && g_client->session == session) {
		g_writable_epoch++;
		g_tx_ready = 1;
	}
	ctl_unlock();
	ctl_wake();
}

int
gta4l_wifi_ctl_publish(uint64_t session, const void *bytes, size_t length)
{
	struct nw_control_view view;
	struct ctl_item *item;

	if (!g_initialized || !bytes ||
	    nw_control_decode(bytes, length, &view) != 0 ||
	    view.header.kind != NW_CONTROL_EVENT ||
	    view.header.session != session) {
		return NW_CONTROL_INVALID;
	}
	item = ctl_new_message(CTL_ITEM_SEND, session, length);
	if (!item) {
		return NW_CONTROL_NO_MEMORY;
	}
	memcpy(ctl_item_bytes(item), bytes, length);
	item->length = length;
	ctl_lock();
	g_stats.events++;
	ctl_unlock();
	return ctl_enqueue_send(item);
}

int
gta4l_wifi_ctl_pending(void)
{
	int pending;

	if (!g_initialized) {
		return 0;
	}
	ctl_lock();
	pending = (g_rx_head != NULL) ||
	    (g_tx_head != NULL &&
	    (g_tx_ready || !g_client ||
	    g_tx_head->session != g_client->session));
	ctl_unlock();
	return pending;
}

void
gta4l_wifi_ctl_step(void)
{
	unsigned budget;

	if (!g_initialized) {
		return;
	}
	for (budget = 0; budget < 16u; budget++) {
		struct ctl_item *item;

		ctl_lock();
		item = ctl_pop(&g_rx_head, &g_rx_tail);
		if (item) {
			g_stats.rx_items--;
			g_stats.rx_bytes -= item->capacity;
		}
		ctl_unlock();
		if (!item) {
			break;
		}
		if (item->kind == CTL_ITEM_OPEN) {
			if (ctl_active(item->session) && g_dispatch.opened) {
				g_dispatch.opened(g_dispatch.context,
				    item->session);
			}
		} else if (item->kind == CTL_ITEM_CLOSE) {
			if (g_dispatch.closed) {
				g_dispatch.closed(g_dispatch.context,
				    item->session);
			}
			g_plat.free(g_plat.context, item->owner,
			    sizeof(*item->owner));
		} else {
			ctl_run_request(item);
			ctl_release_message(item);
		}
	}
	ctl_flush_send();
}

void
gta4l_wifi_ctl_stats_get(struct gta4l_wifi_ctl_stats *out)
{
	if (!out) {
		return;
	}
	if (!g_initialized) {
		memset(out, 0, sizeof(*out));
		return;
	}
	ctl_lock();
	*out = g_stats;
	out->active_session = g_client ? g_client->session : 0;
	ctl_unlock();
}

void
gta4l_wifi_ctl_shutdown(void)
{
	if (!g_initialized) {
		return;
	}
	ctl_lock();
	g_bound = 0;
	if (g_client) {
		ctl_detach_locked(g_client->session);
	}
	ctl_unlock();
	while (gta4l_wifi_ctl_pending()) {
		gta4l_wifi_ctl_step();
	}
	memset(&g_dispatch, 0, sizeof(g_dispatch));
}
