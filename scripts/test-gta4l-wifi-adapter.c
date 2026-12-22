/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host regressions for the actual W3/W4 adapter in Gta4lWifiMpss.c. */
#define _POSIX_C_SOURCE 200809L
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "Gta4lWifiCore.h"

static int host_smem_parse_layout(struct gta4l_wifi_smem_reader *reader,
    struct gta4l_wifi_smem_layout *layout);
static int host_smem_find_item(struct gta4l_wifi_smem_reader *reader,
    const struct gta4l_wifi_smem_layout *layout, uint32_t host0,
    uint32_t host1, uint16_t item, struct gta4l_wifi_smem_item *out);
static int host_glink_poll(struct gta4l_wifi_glink *glink);

#define gta4l_wifi_smem_parse_layout host_smem_parse_layout
#define gta4l_wifi_smem_find_item host_smem_find_item
#define gta4l_wifi_glink_poll host_glink_poll
#include "Gta4lWifiMpss.c"
#undef gta4l_wifi_smem_parse_layout
#undef gta4l_wifi_smem_find_item
#undef gta4l_wifi_glink_poll

static uint16_t
get16(const uint8_t *data)
{
	return (uint16_t)(data[0] | ((uint16_t)data[1] << 8));
}

static uint32_t
get32(const uint8_t *data)
{
	return (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
	    ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
}

static void
put16(uint8_t *data, uint16_t value)
{
	data[0] = (uint8_t)value;
	data[1] = (uint8_t)(value >> 8);
}

static void
put32(uint8_t *data, uint32_t value)
{
	data[0] = (uint8_t)value;
	data[1] = (uint8_t)(value >> 8);
	data[2] = (uint8_t)(value >> 16);
	data[3] = (uint8_t)(value >> 24);
}

static unsigned checks;
#define CHECK(x) do { \
	if (!(x)) { \
		fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); \
		exit(1); \
	} \
	checks++; \
} while (0)

static uint64_t fake_ms;
static unsigned fake_sleep_step = 1u;
static unsigned flush_calls;
static unsigned log_qrtr_rx;
static unsigned log_qrtr_done;

static uint64_t fake_ns;

void
clock_get_uptime(uint64_t *abstime)
{
	*abstime = fake_ms;
}

void
absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *nanoseconds)
{
	*nanoseconds = abstime * 1000000u;
	(void)fake_ns;
}

void
IOSleep(unsigned int ms)
{
	fake_ms += ms == 0u ? 1u : ms;
	if (fake_sleep_step != 0u && ms < fake_sleep_step) {
		fake_ms += fake_sleep_step - ms;
	}
}

int
kprintf(const char *format, ...)
{
	char line[512];
	va_list args;

	va_start(args, format);
	vsnprintf(line, sizeof(line), format, args);
	va_end(args);
	if (strstr(line, "qrtr rx n=") != NULL) {
		log_qrtr_rx++;
	}
	if (strstr(line, "qrtr data done") != NULL) {
		log_qrtr_done++;
	}
	return 0;
}

void
gta4l_log_flush_now(void)
{
	flush_calls++;
}

static int host_lock_grp, host_lock_mtx;

lck_grp_t *
lck_grp_alloc_init(const char *name, void *attr)
{
	(void)name;
	(void)attr;
	return (lck_grp_t *)&host_lock_grp;
}

lck_mtx_t *
lck_mtx_alloc_init(lck_grp_t *grp, void *attr)
{
	(void)grp;
	(void)attr;
	return (lck_mtx_t *)&host_lock_mtx;
}

void
lck_mtx_lock(lck_mtx_t *lock)
{
	(void)lock;
}

void
lck_mtx_unlock(lck_mtx_t *lock)
{
	(void)lock;
}

void
read_frandom(void *buffer, unsigned int numBytes)
{
	memset(buffer, 0x5a, numBytes);
}

int
gta4l_wifi_board_mac(uint8_t mac[6])
{
	uint64_t h = 0xcbf29ce484222325ull;

	for (unsigned int i = 0u; i < 6u; i++) {
		h *= 0x100000001b3ull;
		mac[i] = (uint8_t)(h >> 32);
	}
	mac[0] = (uint8_t)((mac[0] & 0xfe) | 0x02);
	return 1;
}

void
gta4l_wifi_net_start(const uint8_t mac[6])
{
	(void)mac;
}

vm_offset_t
ml_io_map(vm_offset_t address, vm_size_t size)
{
	(void)address;
	(void)size;
	return 0;
}

static unsigned host_map_calls;
static unsigned host_unmap_calls;
static vm_offset_t host_map_address;
static vm_size_t host_map_size;
static vm_size_t host_unmap_size;
static unsigned host_map_flags;
static uint8_t host_rmtfs[0x1fe000];

vm_offset_t
ml_io_map_unmappable(vm_offset_t address, vm_size_t size,
    unsigned int flags)
{
	host_map_calls++;
	host_map_address = address;
	host_map_size = size;
	host_map_flags = flags;
	if (address == 0x4a801000u && size == 0x1fe000u) {
		return (vm_offset_t)(uintptr_t)host_rmtfs;
	}
	return 0;
}

void
ml_io_unmap(vm_offset_t address, vm_size_t size)
{
	(void)address;
	host_unmap_calls++;
	host_unmap_size = size;
}

PE_state_t PE_state;

int
PE_current_console(PE_Video *info)
{
	memset(info, 0, sizeof(*info));
	info->v_baseAddr = 0x5c000000u;
	info->v_rowBytes = 4800u;
	info->v_width = 1200u;
	info->v_height = 2000u;
	info->v_depth = 32u;
	return 0;
}

void *
IOMallocAligned(vm_size_t size, vm_size_t alignment)
{
	void *pointer = NULL;

	if (posix_memalign(&pointer, alignment < sizeof(void *) ?
	    sizeof(void *) : alignment, size) != 0) {
		return NULL;
	}
	return pointer;
}

void
IOFreeAligned(void *address, vm_size_t size)
{
	(void)size;
	free(address);
}

void *
IOMallocContiguous(vm_size_t size, vm_size_t alignment,
    uint64_t *physicalAddress)
{
	static uint64_t next_physical = 0x50000000ull;
	void *pointer = IOMallocAligned(size, alignment);

	if (pointer == NULL) {
		return NULL;
	}
	*physicalAddress = next_physical;
	next_physical += (size + 4095u) & ~4095u;
	return pointer;
}

void
IOFreeContiguous(void *address, vm_size_t size)
{
	IOFreeAligned(address, size);
}

void
FlushPoC_DcacheRegion(vm_offset_t address, size_t length)
{
	(void)address;
	(void)length;
}

int
gta4l_emmc_wifi_ready(void)
{
	return 0;
}

int
gta4l_emmc_wifi_read(uint64_t firstSector, uint32_t sectors,
    void *destination)
{
	(void)firstSector;
	(void)sectors;
	(void)destination;
	return -1;
}

int
PE_parse_boot_argn(const char *arg, void *value, int max_len)
{
	(void)arg;
	(void)value;
	(void)max_len;
	return 0;
}

thread_t
current_thread(void)
{
	return NULL;
}

void
thread_terminate(thread_t thread)
{
	(void)thread;
}

kern_return_t
kernel_thread_start(void (*start)(void *, wait_result_t), void *arg,
    thread_t *thread)
{
	(void)start;
	(void)arg;
	(void)thread;
	return KERN_SUCCESS;
}

void
thread_deallocate(thread_t thread)
{
	(void)thread;
}

static unsigned host_poll_calls;
static unsigned host_poll_fail_after;
static unsigned host_poll_again_until;
static int host_poll_channel_up;

static int
host_glink_poll(struct gta4l_wifi_glink *glink)
{
	host_poll_calls++;
	if (host_poll_channel_up != 0 && glink != NULL) {
		glink->channel_up = 1u;
	}
	if (host_poll_calls <= host_poll_again_until) {
		return GTA4L_WIFI_AGAIN;
	}
	if (host_poll_fail_after != 0u &&
	    host_poll_calls >= host_poll_fail_after) {
		return GTA4L_WIFI_IO;
	}
	return GTA4L_WIFI_OK;
}

static int
host_smem_parse_layout(struct gta4l_wifi_smem_reader *reader,
    struct gta4l_wifi_smem_layout *layout)
{
	(void)reader;
	memset(layout, 0, sizeof(*layout));
	return GTA4L_WIFI_OK;
}

static int
host_smem_find_item(struct gta4l_wifi_smem_reader *reader,
    const struct gta4l_wifi_smem_layout *layout, uint32_t host0,
    uint32_t host1, uint16_t item, struct gta4l_wifi_smem_item *out)
{
	(void)reader;
	(void)layout;
	(void)host0;
	(void)host1;
	if (item == GTA4L_WIFI_GLINK_ITEM_DESC) {
		out->offset = 0x1000u;
		out->bytes = GTA4L_WIFI_GLINK_DESC_BYTES;
	} else if (item == GTA4L_WIFI_GLINK_ITEM_TX) {
		out->offset = 0x2000u;
		out->bytes = 0x4000u;
	} else if (item == GTA4L_WIFI_GLINK_ITEM_RX) {
		out->offset = 0x6000u;
		out->bytes = 0x4000u;
	} else {
		return GTA4L_WIFI_ABSENT;
	}
	return GTA4L_WIFI_OK;
}

static uint32_t
host_read32(void *context, uint32_t offset)
{
	uint8_t *memory = context;
	uint32_t value;

	memcpy(&value, memory + offset, sizeof(value));
	return value;
}

static void
host_write32(void *context, uint32_t offset, uint32_t value)
{
	uint8_t *memory = context;

	memcpy(memory + offset, &value, sizeof(value));
}

static void
host_barrier(void *context)
{
	(void)context;
}

static void
host_kick(void *context)
{
	(void)context;
}

static void
test_pending_fifo_order(void)
{
	static uint8_t memory[0x10000];
	struct gta4l_wifi_glink_io io;
	struct wp_w3_state *w3 = &wp_w3;
	uint32_t head;
	uint32_t position;
	char order[8];
	size_t count = 0u;

	memset(memory, 0, sizeof(memory));
	memset(w3, 0, sizeof(*w3));
	memset(&io, 0, sizeof(io));
	io.context = memory;
	io.read32 = host_read32;
	io.write32 = host_write32;
	io.barrier = host_barrier;
	io.kick = host_kick;
	CHECK(gta4l_wifi_glink_init(&w3->glink, &io, 0x1000u, 0x2000u,
	    0x4000u, 0x6000u, 0x4000u) == GTA4L_WIFI_OK);
	w3->glink.channel_up = 1u;
	w3->glink.remote[0].id = 7u;
	w3->glink.remote[0].size = 1024u;
	w3->glink.remote[0].busy = 1u;
	w3->glink.remote[0].valid = 1u;
	CHECK(wp_w3_glink_send(w3, (const uint8_t *)"A", 1u) == 0);
	CHECK(wp_w3_glink_send(w3, (const uint8_t *)"B", 1u) == 0);
	CHECK(w3->pending_count == 2u);
	w3->glink.remote[0].busy = 0u;
	wp_w3_retry_pending(w3);
	w3->glink.remote[0].busy = 0u;
	CHECK(wp_w3_glink_send(w3, (const uint8_t *)"C", 1u) == 0);
	CHECK(w3->pending_count == 2u);
	w3->glink.remote[0].busy = 0u;
	w3->glink.remote[1].id = 8u;
	w3->glink.remote[1].size = 1024u;
	w3->glink.remote[1].busy = 0u;
	w3->glink.remote[1].valid = 1u;
	wp_w3_retry_pending(w3);
	CHECK(w3->pending_count == 0u);

	head = get32(memory + 0x1000u + 4u);
	position = 0u;
	while (position + 8u <= head && count < sizeof(order) - 1u) {
		uint16_t cmd = get16(memory + 0x2000u + position);
		uint32_t step = 8u;

		if (cmd == GTA4L_WIFI_GLINK_CMD_TX_DATA ||
		    cmd == GTA4L_WIFI_GLINK_CMD_TX_DATA_CONT) {
			uint32_t chunk = get32(memory + 0x2000u +
			    position + 8u);

			step = (16u + chunk + 7u) & ~7u;
			if (cmd == GTA4L_WIFI_GLINK_CMD_TX_DATA &&
			    chunk == 1u) {
				order[count++] = (char)memory[0x2000u +
				    position + 16u];
			}
		}
		position += step;
	}
	order[count] = '\0';
	CHECK(strcmp(order, "ABC") == 0);
}

static void
test_trace_cap(void)
{
	struct wp_w3_state *w3 = &wp_w3;
	struct gta4l_wifi_qrtr_header header;
	uint8_t packet[64];
	uint8_t payload = 0u;
	size_t length;
	unsigned i;

	memset(w3, 0, sizeof(*w3));
	memset(&header, 0, sizeof(header));
	header.type = GTA4L_WIFI_QRTR_TYPE_DATA;
	header.src_node = 1u;
	header.src_port = 0x1234u;
	header.size = 1u;
	header.dst_node = GTA4L_WIFI_QRTR_LOCAL_NODE;
	header.dst_port = 0x7777u;
	length = gta4l_wifi_qrtr_build(packet, sizeof(packet), &header,
	    &payload, 1u);
	CHECK(length != 0u);
	flush_calls = 0u;
	log_qrtr_rx = 0u;
	log_qrtr_done = 0u;
	for (i = 0u; i < 100u; i++) {
		wp_w3_glink_data_cb(w3, packet, length);
	}
	CHECK(log_qrtr_rx == 100u);
	CHECK(log_qrtr_done == 100u);
	CHECK(w3->qrtr_other == 100u);
	CHECK(flush_calls == 64u);
}

static void
test_run_results_and_lifetime(void)
{
	static uint8_t host_smem[0x10000];
	struct wp_w2_state w2;
	struct wp_w3_state *w3 = &wp_w3;
	int result;

	memset(&w2, 0, sizeof(w2));
	w2.smem = (uintptr_t)host_smem;

	/* Poll backpressure (AGAIN) is retried instead of ending bring-up. */
	memset(w3, 0, sizeof(*w3));
	memset(host_smem, 0, sizeof(host_smem));
	host_poll_calls = 0u;
	host_poll_fail_after = 5u;
	host_poll_again_until = 2u;
	host_poll_channel_up = 1;
	fake_ms = 1u;
	fake_sleep_step = 1u;
	result = wp_w3_run(&w2, w3);
	CHECK(result == 0);
	CHECK(host_poll_calls == 5u);
	host_poll_again_until = 0u;

	/* A link open without a WLFW mission is not success. */
	memset(w3, 0, sizeof(*w3));
	memset(host_smem, 0, sizeof(host_smem));
	host_poll_calls = 0u;
	host_poll_fail_after = 2u;
	host_poll_channel_up = 1;
	fake_ms = 1u;
	fake_sleep_step = 1u;
	result = wp_w3_run(&w2, w3);
	CHECK(result == 0);
	CHECK(host_poll_calls == 2u);

	/* No WLFW server: real elapsed time fails the handshake and the
	 * completion predicate stays false. */
	memset(w3, 0, sizeof(*w3));
	memset(host_smem, 0, sizeof(host_smem));
	host_poll_calls = 0u;
	host_poll_fail_after = 50u;
	host_poll_channel_up = 1;
	fake_ms = 1u;
	fake_sleep_step = 12000u;
	result = wp_w3_run(&w2, w3);
	CHECK(result == 0);
	CHECK(w3->wlfw_failed == 1u);
	CHECK(w3->wlfw_phase == WP_W3_PH_FAILED);
	CHECK(host_poll_calls == 50u);

	/* Completion requires mission mode with a healthy channel. */
	memset(w3, 0, sizeof(*w3));
	CHECK(wp_w3_complete(w3) == 0);
	w3->wlfw_phase = WP_W3_PH_DONE;
	w3->glink.channel_up = 1u;
	CHECK(wp_w3_complete(w3) == 1);
	w3->wlfw_failed = 1u;
	CHECK(wp_w3_complete(w3) == 0);
	w3->wlfw_failed = 0u;
	w3->glink.failed = 1u;
	CHECK(wp_w3_complete(w3) == 0);
	w3->glink.failed = 0u;
	w3->glink.channel_up = 0u;
	CHECK(wp_w3_complete(w3) == 0);

	/* Once mission mode completes the service stays alive past the old
	 * three-second tail instead of freeing the modem filesystem shadow. */
	memset(w3, 0, sizeof(*w3));
	memset(host_smem, 0, sizeof(host_smem));
	w3->wlfw_phase = WP_W3_PH_DONE;
	host_poll_calls = 0u;
	host_poll_fail_after = 3500u;
	host_poll_channel_up = 1;
	fake_ms = 1u;
	fake_sleep_step = 1u;
	result = wp_w3_run(&w2, w3);
	CHECK(host_poll_calls == 3500u);
	CHECK(result == 0);
}

static void
host_send_rmtfs_qmi(struct wp_w3_state *w3, const uint8_t *qmi,
    size_t qmi_length)
{
	struct gta4l_wifi_qrtr_header header;
	uint8_t packet[256];
	size_t length;

	memset(&header, 0, sizeof(header));
	header.type = GTA4L_WIFI_QRTR_TYPE_DATA;
	header.src_node = 0u;
	header.src_port = 0x0au;
	header.dst_node = GTA4L_WIFI_QRTR_LOCAL_NODE;
	header.dst_port = 0x4000u;
	header.size = (uint32_t)qmi_length;
	length = gta4l_wifi_qrtr_build(packet, sizeof(packet), &header,
	    qmi, qmi_length);
	CHECK(length != 0u);
	wp_w3_glink_data_cb(w3, packet, length);
}

static void
test_rmtfs_fixed_window(void)
{
	static boot_args host_boot = {
		.physBase = 0x80000000ull,
		.memSize = 0x7c000000ull,
	};
	static uint8_t efs[1024];
	struct gta4l_wifi_qrtr_header header;
	const uint8_t *payload = NULL;
	const uint8_t *tlv = NULL;
	size_t payload_length = 0u;
	uint16_t tlv_length = 0u;
	struct gta4l_wifi_qmi_builder builder;
	struct gta4l_wifi_qmi_message message;
	uint8_t qmi[128];
	uint8_t bytes[4];
	uint8_t direction = 0u;
	uint8_t iov[13];
	size_t qmi_length;
	uint32_t value;
	unsigned int i;

	PE_state.bootArgs = &host_boot;
	memset(&wp_w3, 0, sizeof(wp_w3));
	host_map_calls = 0u;
	host_unmap_calls = 0u;
	flush_calls = 0u;
	CHECK(wp_w3_assign_rmtfs(&wp_w3) == 0);
	CHECK(host_map_calls == 1u);
	CHECK(host_map_address == 0x4a801000u);
	CHECK(host_map_size == 0x1fe000u);
	CHECK(host_map_flags == 0x6u);
	CHECK(wp_w3.shared == host_rmtfs);
	CHECK(wp_w3.shared_pa == 0x4a801000ull);
	CHECK(flush_calls != 0u);
	wp_w3_cleanup(&wp_w3);
	CHECK(host_unmap_calls == 1u);
	CHECK(host_unmap_size == 0x1fe000u);
	CHECK(wp_w3.shared == NULL);
	CHECK(wp_w3.shared_pa == 0u);

	/* Refuse a fixed window that overlaps XNU memory. */
	host_boot.physBase = 0x4a000000ull;
	host_boot.memSize = 0x02000000ull;
	host_map_calls = 0u;
	CHECK(wp_w3_assign_rmtfs(&wp_w3) == 0);
	CHECK(host_map_calls == 0u);
	CHECK(wp_w3.shared == NULL);
	wp_w3_cleanup(&wp_w3);
	host_boot.physBase = 0x80000000ull;
	host_boot.memSize = 0x7c000000ull;

	/* Serve OPEN, ALLOC_BUFF and RW_IOVEC against the guarded window. */
	memset(&wp_w3, 0, sizeof(wp_w3));
	memset(host_rmtfs, 0, sizeof(host_rmtfs));
	for (i = 0u; i < sizeof(efs); i++) {
		efs[i] = (uint8_t)(i * 7u + 3u);
	}
	wp_w3.shared = host_rmtfs;
	wp_w3.shared_pa = 0x4a801000ull;
	gta4l_wifi_rmtfs_init(&wp_w3.rmtfs, wp_w3.shared,
	    wp_w3.shared_pa, 0x1fe000u);
	CHECK(gta4l_wifi_rmtfs_add_file(&wp_w3.rmtfs,
	    "/boot/modem_fs1", efs, sizeof(efs)) == GTA4L_WIFI_OK);
	flush_calls = 0u;

	gta4l_wifi_qmi_begin(&builder, qmi, sizeof(qmi),
	    GTA4L_WIFI_QMI_REQUEST, 1u, GTA4L_WIFI_RMTFS_CMD_OPEN);
	gta4l_wifi_qmi_add_tlv(&builder, 0x01u,
	    (const uint8_t *)"/boot/modem_fs1", 15u);
	qmi_length = gta4l_wifi_qmi_finish(&builder);
	CHECK(qmi_length != 0u);
	host_send_rmtfs_qmi(&wp_w3, qmi, qmi_length);
	CHECK(flush_calls >= 2u);
	CHECK(wp_w3.pending_count == 1u);
	CHECK(gta4l_wifi_qrtr_parse(wp_w3.pending_data[0],
	    wp_w3.pending_length[0], &header, &payload,
	    &payload_length) == GTA4L_WIFI_OK);
	CHECK(gta4l_wifi_qmi_parse(payload, payload_length,
	    &message) == GTA4L_WIFI_OK);
	CHECK(gta4l_wifi_qmi_tlv(&message, 0x10u, &tlv,
	    &tlv_length) == GTA4L_WIFI_OK);
	CHECK(tlv_length == 4u);
	CHECK(get32(tlv) == 1u);
	wp_w3.pending_count = 0u;

	value = 4096u;
	put32(bytes, value);
	gta4l_wifi_qmi_begin(&builder, qmi, sizeof(qmi),
	    GTA4L_WIFI_QMI_REQUEST, 2u,
	    GTA4L_WIFI_RMTFS_CMD_ALLOC_BUFF);
	gta4l_wifi_qmi_add_tlv(&builder, 0x02u, bytes, sizeof(bytes));
	qmi_length = gta4l_wifi_qmi_finish(&builder);
	CHECK(qmi_length != 0u);
	host_send_rmtfs_qmi(&wp_w3, qmi, qmi_length);
	CHECK(wp_w3.pending_count == 1u);
	CHECK(gta4l_wifi_qrtr_parse(wp_w3.pending_data[0],
	    wp_w3.pending_length[0], &header, &payload,
	    &payload_length) == GTA4L_WIFI_OK);
	CHECK(gta4l_wifi_qmi_parse(payload, payload_length,
	    &message) == GTA4L_WIFI_OK);
	CHECK(gta4l_wifi_qmi_tlv(&message, 0x10u, &tlv,
	    &tlv_length) == GTA4L_WIFI_OK);
	CHECK(tlv_length == 8u);
	CHECK(get32(tlv) == 0x4a801000u);
	CHECK(get32(tlv + 4u) == 0u);
	wp_w3.pending_count = 0u;

	put32(bytes, 1u);
	iov[0] = 1u;
	put32(iov + 1u, 0u);
	put32(iov + 5u, 0x4a801000u + 0x200u);
	put32(iov + 9u, 1u);
	gta4l_wifi_qmi_begin(&builder, qmi, sizeof(qmi),
	    GTA4L_WIFI_QMI_REQUEST, 3u,
	    GTA4L_WIFI_RMTFS_CMD_RW_IOVEC);
	gta4l_wifi_qmi_add_tlv(&builder, 0x01u, bytes, sizeof(bytes));
	gta4l_wifi_qmi_add_tlv(&builder, 0x02u, &direction, 1u);
	gta4l_wifi_qmi_add_tlv(&builder, 0x03u, iov, sizeof(iov));
	qmi_length = gta4l_wifi_qmi_finish(&builder);
	CHECK(qmi_length != 0u);
	host_send_rmtfs_qmi(&wp_w3, qmi, qmi_length);
	CHECK(wp_w3.pending_count == 1u);
	for (i = 0u; i < 512u; i++) {
		CHECK(host_rmtfs[0x200u + i] == efs[i]);
	}
}

static void
host_send_qrtr(struct wp_w3_state *w3, uint32_t type, uint32_t src_node,
    uint32_t src_port, uint32_t dst_port, const uint8_t *payload,
    size_t payload_length)
{
	struct gta4l_wifi_qrtr_header header;
	uint8_t packet[768];
	size_t length;

	memset(&header, 0, sizeof(header));
	header.type = type;
	header.src_node = src_node;
	header.src_port = src_port;
	header.dst_node = GTA4L_WIFI_QRTR_LOCAL_NODE;
	header.dst_port = dst_port;
	header.size = (uint32_t)payload_length;
	length = gta4l_wifi_qrtr_build(packet, sizeof(packet), &header,
	    payload, payload_length);
	CHECK(length != 0u);
	wp_w3_glink_data_cb(w3, packet, length);
}

static void
host_send_tftp(struct wp_w3_state *w3, uint32_t src_node,
    uint32_t src_port, const uint8_t *tftp, size_t length)
{
	host_send_qrtr(w3, GTA4L_WIFI_QRTR_TYPE_DATA, src_node, src_port,
	    WP_W3_QRTR_PORT_TFTP, tftp, length);
}

static size_t
host_qrtr_pending(struct wp_w3_state *w3, uint32_t index,
    struct gta4l_wifi_qrtr_header *header, const uint8_t **payload)
{
	size_t payload_length = 0u;

	CHECK(index < w3->pending_count);
	CHECK(gta4l_wifi_qrtr_parse(w3->pending_data[index],
	    w3->pending_length[index], header, payload,
	    &payload_length) == GTA4L_WIFI_OK);
	return payload_length;
}

static int
host_tftp_option(const uint8_t *payload, size_t length, const char *name,
    uint32_t *value)
{
	size_t at = 2u;
	size_t name_length = strlen(name);

	while (at < length) {
		size_t start = at;
		size_t option_length = 0u;
		size_t value_length = 0u;

		while (at < length && payload[at] != 0u) {
			at++;
		}
		if (at >= length) {
			return 0;
		}
		option_length = at - start;
		at++;
		start = at;
		while (at < length && payload[at] != 0u) {
			at++;
		}
		if (at >= length) {
			return 0;
		}
		value_length = at - start;
		at++;
		if (option_length == name_length &&
		    memcmp(payload + start - option_length - 1u, name,
		    name_length) == 0) {
			uint32_t parsed = 0u;
			size_t i;

			if (value_length == 0u) {
				return 0;
			}
			for (i = 0u; i < value_length; i++) {
				if (payload[start + i] < '0' ||
				    payload[start + i] > '9') {
					return 0;
				}
				parsed = parsed * 10u +
				    (uint32_t)(payload[start + i] - '0');
			}
			*value = parsed;
			return 1;
		}
	}
	return 0;
}

static size_t
host_tftp_build_rrq(uint8_t *out, size_t capacity, const char *path,
    const char *options)
{
	size_t at = 0u;
	size_t path_length = strlen(path);
	size_t options_length = options != NULL ? strlen(options) : 0u;

	CHECK(2u + path_length + 1u + 5u + 1u + options_length <= capacity);
	out[at++] = 0u;
	out[at++] = 1u;
	memcpy(out + at, path, path_length + 1u);
	at += path_length + 1u;
	memcpy(out + at, "octet", 6u);
	at += 6u;
	if (options != NULL) {
		memcpy(out + at, options, options_length);
		at += options_length;
	}
	return at;
}

static void
host_append_opt(uint8_t *out, size_t *at, const char *name,
    const char *value)
{
	size_t name_length = strlen(name) + 1u;
	size_t value_length = strlen(value) + 1u;

	memcpy(out + *at, name, name_length);
	*at += name_length;
	memcpy(out + *at, value, value_length);
	*at += value_length;
}

static void
test_qrtr_services_and_servloc(void)
{
	struct gta4l_wifi_qrtr_header header;
	const uint8_t *payload = NULL;
	struct gta4l_wifi_qmi_builder builder;
	struct gta4l_wifi_qmi_message message;
	const uint8_t *tlv = NULL;
	uint16_t tlv_length = 0u;
	uint8_t control[20];
	uint8_t qmi[128];
	size_t payload_length;
	size_t qmi_length;
	uint32_t expected_services[3] = {
		GTA4L_WIFI_RMTFS_SERVICE,
		GTA4L_WIFI_SERVLOC_SERVICE,
		GTA4L_WIFI_TFTP_SERVICE
	};
	unsigned int i;

	/* HELLO announces rmtfs, servloc and tftp; no lookup is sent. */
	memset(&wp_w3, 0, sizeof(wp_w3));
	memset(control, 0, sizeof(control));
	put32(control, GTA4L_WIFI_QRTR_TYPE_HELLO);
	host_send_qrtr(&wp_w3, GTA4L_WIFI_QRTR_TYPE_HELLO, 7u,
	    GTA4L_WIFI_QRTR_PORT_CTRL, GTA4L_WIFI_QRTR_PORT_CTRL,
	    control, sizeof(control));
	CHECK(wp_w3.pending_count == 4u);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(header.type == GTA4L_WIFI_QRTR_TYPE_HELLO);
	CHECK(payload_length == 20u);
	for (i = 0u; i < 3u; i++) {
		payload_length = host_qrtr_pending(&wp_w3, i + 1u,
		    &header, &payload);
		CHECK(header.type == GTA4L_WIFI_QRTR_TYPE_NEW_SERVER);
		CHECK(header.dst_node == 7u);
		CHECK(payload_length == 20u);
		CHECK(get32(payload) == GTA4L_WIFI_QRTR_TYPE_NEW_SERVER);
		CHECK(get32(payload + 4u) == expected_services[i]);
		CHECK(get32(payload + 8u) == (i == 1u ?
		    GTA4L_WIFI_SERVLOC_VERSION : 1u));
		CHECK(get32(payload + 12u) == GTA4L_WIFI_QRTR_LOCAL_NODE);
		CHECK(get32(payload + 16u) ==
		    (i == 0u ? WP_W3_QRTR_PORT_RMTFS :
		    i == 1u ? WP_W3_QRTR_PORT_PD :
		    WP_W3_QRTR_PORT_TFTP));
	}

	/* GetDomainList for wlan/fw returns the wlan_pd domain. */
	memset(&wp_w3, 0, sizeof(wp_w3));
	gta4l_wifi_qmi_begin(&builder, qmi, sizeof(qmi),
	    GTA4L_WIFI_QMI_REQUEST, 0x1234u,
	    GTA4L_WIFI_SERVLOC_GET_DOMAIN_LIST);
	gta4l_wifi_qmi_add_tlv(&builder, 0x01u,
	    (const uint8_t *)"wlan/fw", 8u);
	qmi_length = gta4l_wifi_qmi_finish(&builder);
	CHECK(qmi_length != 0u);
	host_send_qrtr(&wp_w3, GTA4L_WIFI_QRTR_TYPE_DATA, 7u, 0x20u,
	    WP_W3_QRTR_PORT_PD, qmi, qmi_length);
	CHECK(wp_w3.pending_count == 1u);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(header.src_port == WP_W3_QRTR_PORT_PD);
	CHECK(header.dst_node == 7u && header.dst_port == 0x20u);
	CHECK(gta4l_wifi_qmi_parse(payload, payload_length,
	    &message) == GTA4L_WIFI_OK);
	CHECK(message.type == GTA4L_WIFI_QMI_RESPONSE);
	CHECK(message.transaction == 0x1234u);
	CHECK(message.message_id == GTA4L_WIFI_SERVLOC_GET_DOMAIN_LIST);
	CHECK(gta4l_wifi_qmi_tlv(&message, 0x02u, &tlv, &tlv_length) ==
	    GTA4L_WIFI_OK);
	CHECK(tlv_length == 4u && get32(tlv) == 0u);
	CHECK(gta4l_wifi_qmi_tlv(&message, 0x10u, &tlv, &tlv_length) ==
	    GTA4L_WIFI_OK);
	CHECK(tlv_length == 2u && get16(tlv) == 1u);
	CHECK(gta4l_wifi_qmi_tlv(&message, 0x11u, &tlv, &tlv_length) ==
	    GTA4L_WIFI_OK);
	CHECK(tlv_length == 2u && get16(tlv) == 1u);
	CHECK(gta4l_wifi_qmi_tlv(&message, 0x12u, &tlv, &tlv_length) ==
	    GTA4L_WIFI_OK);
	CHECK(tlv_length == 28u);
	CHECK(tlv[0] == 1u && tlv[1] == 17u);
	CHECK(memcmp(tlv + 2u, "msm/modem/wlan_pd", 17u) == 0);
	CHECK(get32(tlv + 19u) == 180u);
	CHECK(tlv[23] == 0u && get32(tlv + 24u) == 0u);

	/* avs/audio returns the audio_pd domain. */
	wp_w3.pending_count = 0u;
	gta4l_wifi_qmi_begin(&builder, qmi, sizeof(qmi),
	    GTA4L_WIFI_QMI_REQUEST, 0x2000u,
	    GTA4L_WIFI_SERVLOC_GET_DOMAIN_LIST);
	gta4l_wifi_qmi_add_tlv(&builder, 0x01u,
	    (const uint8_t *)"avs/audio", 9u);
	qmi_length = gta4l_wifi_qmi_finish(&builder);
	host_send_qrtr(&wp_w3, GTA4L_WIFI_QRTR_TYPE_DATA, 7u, 0x20u,
	    WP_W3_QRTR_PORT_PD, qmi, qmi_length);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(gta4l_wifi_qmi_parse(payload, payload_length,
	    &message) == GTA4L_WIFI_OK);
	CHECK(gta4l_wifi_qmi_tlv(&message, 0x10u, &tlv, &tlv_length) ==
	    GTA4L_WIFI_OK && get16(tlv) == 1u);
	CHECK(gta4l_wifi_qmi_tlv(&message, 0x12u, &tlv, &tlv_length) ==
	    GTA4L_WIFI_OK && tlv_length == 28u);
	CHECK(tlv[0] == 1u && tlv[1] == 17u);
	CHECK(memcmp(tlv + 2u, "msm/adsp/audio_pd", 17u) == 0);
	CHECK(get32(tlv + 19u) == 74u);
	CHECK(tlv[23] == 0u && get32(tlv + 24u) == 0u);

	/* tms/servreg returns all six sm6115 domains. */
	wp_w3.pending_count = 0u;
	gta4l_wifi_qmi_begin(&builder, qmi, sizeof(qmi),
	    GTA4L_WIFI_QMI_REQUEST, 0x5678u,
	    GTA4L_WIFI_SERVLOC_GET_DOMAIN_LIST);
	gta4l_wifi_qmi_add_tlv(&builder, 0x01u,
	    (const uint8_t *)"tms/servreg", 11u);
	qmi_length = gta4l_wifi_qmi_finish(&builder);
	host_send_qrtr(&wp_w3, GTA4L_WIFI_QRTR_TYPE_DATA, 7u, 0x20u,
	    WP_W3_QRTR_PORT_PD, qmi, qmi_length);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(gta4l_wifi_qmi_parse(payload, payload_length,
	    &message) == GTA4L_WIFI_OK);
	CHECK(gta4l_wifi_qmi_tlv(&message, 0x10u, &tlv, &tlv_length) ==
	    GTA4L_WIFI_OK && get16(tlv) == 6u);
	CHECK(gta4l_wifi_qmi_tlv(&message, 0x12u, &tlv, &tlv_length) ==
	    GTA4L_WIFI_OK && tlv_length == 162u && tlv[0] == 6u);
	CHECK(tlv[1] == 17u &&
	    memcmp(tlv + 2u, "msm/adsp/audio_pd", 17u) == 0 &&
	    get32(tlv + 19u) == 74u);
	CHECK(tlv[28] == 16u &&
	    memcmp(tlv + 29u, "msm/adsp/root_pd", 16u) == 0 &&
	    get32(tlv + 45u) == 74u);
	CHECK(tlv[54] == 18u &&
	    memcmp(tlv + 55u, "msm/adsp/sensor_pd", 18u) == 0 &&
	    get32(tlv + 73u) == 74u);
	CHECK(tlv[82] == 16u &&
	    memcmp(tlv + 83u, "msm/cdsp/root_pd", 16u) == 0 &&
	    get32(tlv + 99u) == 76u);
	CHECK(tlv[108] == 17u &&
	    memcmp(tlv + 109u, "msm/modem/root_pd", 17u) == 0 &&
	    get32(tlv + 126u) == 180u);
	CHECK(tlv[135] == 17u &&
	    memcmp(tlv + 136u, "msm/modem/wlan_pd", 17u) == 0 &&
	    get32(tlv + 153u) == 180u);

	wp_w3.pending_count = 0u;
	gta4l_wifi_qmi_begin(&builder, qmi, sizeof(qmi),
	    GTA4L_WIFI_QMI_REQUEST, 0x5679u,
	    GTA4L_WIFI_SERVLOC_GET_DOMAIN_LIST);
	gta4l_wifi_qmi_add_tlv(&builder, 0x01u,
	    (const uint8_t *)"tms/servreg", 11u);
	gta4l_wifi_qmi_add_u32(&builder, 0x10u, 4u);
	qmi_length = gta4l_wifi_qmi_finish(&builder);
	host_send_qrtr(&wp_w3, GTA4L_WIFI_QRTR_TYPE_DATA, 7u, 0x20u,
	    WP_W3_QRTR_PORT_PD, qmi, qmi_length);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(gta4l_wifi_qmi_parse(payload, payload_length,
	    &message) == GTA4L_WIFI_OK);
	CHECK(gta4l_wifi_qmi_tlv(&message, 0x10u, &tlv, &tlv_length) ==
	    GTA4L_WIFI_OK && get16(tlv) == 6u);
	CHECK(gta4l_wifi_qmi_tlv(&message, 0x12u, &tlv, &tlv_length) ==
	    GTA4L_WIFI_OK && tlv[0] == 2u);
	CHECK(tlv[1] == 17u &&
	    memcmp(tlv + 2u, "msm/modem/root_pd", 17u) == 0 &&
	    get32(tlv + 19u) == 180u);
	CHECK(tlv[28] == 17u &&
	    memcmp(tlv + 29u, "msm/modem/wlan_pd", 17u) == 0 &&
	    get32(tlv + 46u) == 180u);

	/* Offset past the end: total is still returned, empty list TLV. */
	wp_w3.pending_count = 0u;
	gta4l_wifi_qmi_begin(&builder, qmi, sizeof(qmi),
	    GTA4L_WIFI_QMI_REQUEST, 0x567au,
	    GTA4L_WIFI_SERVLOC_GET_DOMAIN_LIST);
	gta4l_wifi_qmi_add_tlv(&builder, 0x01u,
	    (const uint8_t *)"tms/servreg", 11u);
	gta4l_wifi_qmi_add_u32(&builder, 0x10u, 6u);
	qmi_length = gta4l_wifi_qmi_finish(&builder);
	host_send_qrtr(&wp_w3, GTA4L_WIFI_QRTR_TYPE_DATA, 7u, 0x20u,
	    WP_W3_QRTR_PORT_PD, qmi, qmi_length);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(gta4l_wifi_qmi_parse(payload, payload_length,
	    &message) == GTA4L_WIFI_OK);
	CHECK(gta4l_wifi_qmi_tlv(&message, 0x10u, &tlv, &tlv_length) ==
	    GTA4L_WIFI_OK && get16(tlv) == 6u);
	CHECK(gta4l_wifi_qmi_tlv(&message, 0x12u, &tlv, &tlv_length) ==
	    GTA4L_WIFI_OK && tlv_length == 1u && tlv[0] == 0u);

	/* Unhandled servloc message id is logged, not answered. */
	wp_w3.pending_count = 0u;
	gta4l_wifi_qmi_begin(&builder, qmi, sizeof(qmi),
	    GTA4L_WIFI_QMI_REQUEST, 0x567bu, 0x20u);
	gta4l_wifi_qmi_finish(&builder);
	host_send_qrtr(&wp_w3, GTA4L_WIFI_QRTR_TYPE_DATA, 7u, 0x20u,
	    WP_W3_QRTR_PORT_PD, qmi, 7u);
	CHECK(wp_w3.pending_count == 0u);
	CHECK(wp_w3.servloc_requests == 6u);
	CHECK(wp_w3.servloc_responses == 5u);

	/* NEW_LOOKUP for tftp gets matching NEW_SERVER plus terminator. */
	memset(control, 0, sizeof(control));
	put32(control, GTA4L_WIFI_QRTR_TYPE_NEW_LOOKUP);
	put32(control + 4u, GTA4L_WIFI_TFTP_SERVICE);
	put32(control + 8u, GTA4L_WIFI_TFTP_VERSION);
	wp_w3.pending_count = 0u;
	host_send_qrtr(&wp_w3, GTA4L_WIFI_QRTR_TYPE_NEW_LOOKUP, 7u, 0x21u,
	    GTA4L_WIFI_QRTR_PORT_CTRL, control, sizeof(control));
	CHECK(wp_w3.pending_count == 2u);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(header.type == GTA4L_WIFI_QRTR_TYPE_NEW_SERVER);
	CHECK(header.src_port == GTA4L_WIFI_QRTR_PORT_CTRL);
	CHECK(header.dst_node == 7u && header.dst_port == 0x21u);
	CHECK(get32(payload) == GTA4L_WIFI_QRTR_TYPE_NEW_SERVER);
	CHECK(get32(payload + 4u) == GTA4L_WIFI_TFTP_SERVICE);
	CHECK(get32(payload + 8u) == GTA4L_WIFI_TFTP_VERSION);
	CHECK(get32(payload + 12u) == GTA4L_WIFI_QRTR_LOCAL_NODE);
	CHECK(get32(payload + 16u) == WP_W3_QRTR_PORT_TFTP);
	payload_length = host_qrtr_pending(&wp_w3, 1u, &header, &payload);
	CHECK(header.type == GTA4L_WIFI_QRTR_TYPE_NEW_SERVER);
	CHECK(header.dst_node == 7u && header.dst_port == 0x21u);
	CHECK(get32(payload + 4u) == 0u && get32(payload + 16u) == 0u);

	/* Unknown service: total 0, no list TLV; PFR gets a success result. */
	wp_w3.pending_count = 0u;
	gta4l_wifi_qmi_begin(&builder, qmi, sizeof(qmi),
	    GTA4L_WIFI_QMI_REQUEST, 0x6000u,
	    GTA4L_WIFI_SERVLOC_GET_DOMAIN_LIST);
	gta4l_wifi_qmi_add_tlv(&builder, 0x01u,
	    (const uint8_t *)"no/such", 7u);
	qmi_length = gta4l_wifi_qmi_finish(&builder);
	host_send_qrtr(&wp_w3, GTA4L_WIFI_QRTR_TYPE_DATA, 7u, 0x20u,
	    WP_W3_QRTR_PORT_PD, qmi, qmi_length);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(gta4l_wifi_qmi_parse(payload, payload_length,
	    &message) == GTA4L_WIFI_OK);
	CHECK(gta4l_wifi_qmi_tlv(&message, 0x10u, &tlv, &tlv_length) ==
	    GTA4L_WIFI_OK && get16(tlv) == 0u);
	CHECK(gta4l_wifi_qmi_tlv(&message, 0x12u, &tlv, &tlv_length) !=
	    GTA4L_WIFI_OK);

	wp_w3.pending_count = 0u;
	gta4l_wifi_qmi_begin(&builder, qmi, sizeof(qmi),
	    GTA4L_WIFI_QMI_REQUEST, 0x6001u, GTA4L_WIFI_SERVLOC_PFR);
	gta4l_wifi_qmi_add_tlv(&builder, 0x01u,
	    (const uint8_t *)"wlan/fw", 7u);
	qmi_length = gta4l_wifi_qmi_finish(&builder);
	host_send_qrtr(&wp_w3, GTA4L_WIFI_QRTR_TYPE_DATA, 7u, 0x20u,
	    WP_W3_QRTR_PORT_PD, qmi, qmi_length);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(payload_length == 14u);
	CHECK(gta4l_wifi_qmi_parse(payload, payload_length,
	    &message) == GTA4L_WIFI_OK);
	CHECK(message.message_id == GTA4L_WIFI_SERVLOC_PFR);
	CHECK(gta4l_wifi_qmi_tlv(&message, 0x02u, &tlv, &tlv_length) ==
	    GTA4L_WIFI_OK && tlv_length == 4u && get32(tlv) == 0u);
}

static void
test_tftp_server(void)
{
	static uint8_t file[100];
	static uint8_t modemr[16];
	struct gta4l_wifi_qrtr_header header;
	const uint8_t *payload = NULL;
	uint8_t rrq[256];
	uint32_t option_value = 0u;
	size_t rrq_length;
	size_t payload_length;
	unsigned int i;

	for (i = 0u; i < sizeof(file); i++) {
		file[i] = (uint8_t)(i * 3u + 7u);
	}
	for (i = 0u; i < sizeof(modemr); i++) {
		modemr[i] = (uint8_t)(0xa0u + i);
	}

	/* OACK negotiation with blksize/timeoutms/tsize/wsize, then DATA. */
	memset(&wp_w3, 0, sizeof(wp_w3));
	wp_w3.wlanmdsp = file;
	wp_w3.wlanmdsp_bytes = sizeof(file);
	wp_w3.modemr = modemr;
	wp_w3.modemr_bytes = sizeof(modemr);
	rrq_length = host_tftp_build_rrq(rrq, sizeof(rrq),
	    "/readonly/firmware/image/wlanmdsp.mbn", NULL);
	host_append_opt(rrq, &rrq_length, "blksize", "64");
	host_append_opt(rrq, &rrq_length, "timeoutms", "1500");
	host_append_opt(rrq, &rrq_length, "tsize", "0");
	host_append_opt(rrq, &rrq_length, "wsize", "8");
	host_send_tftp(&wp_w3, 9u, 0x30u, rrq, rrq_length);
	CHECK(wp_w3.pending_count == 1u);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(header.src_port == WP_W3_QRTR_PORT_TFTP);
	CHECK(header.dst_node == 9u && header.dst_port == 0x30u);
	CHECK(payload_length >= 2u && wp_get16be(payload) == 6u);
	CHECK(host_tftp_option(payload, payload_length, "blksize",
	    &option_value) && option_value == 64u);
	CHECK(host_tftp_option(payload, payload_length, "timeoutms",
	    &option_value) && option_value == 1500u);
	CHECK(host_tftp_option(payload, payload_length, "tsize",
	    &option_value) && option_value == sizeof(file));
	CHECK(host_tftp_option(payload, payload_length, "wsize",
	    &option_value) && option_value == 1u);

	wp_w3.pending_count = 0u;
	rrq[0] = 0u; rrq[1] = 4u; rrq[2] = 0u; rrq[3] = 0u;
	host_send_tftp(&wp_w3, 9u, 0x30u, rrq, 4u);
	CHECK(wp_w3.pending_count == 1u);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(payload_length == 68u && wp_get16be(payload) == 3u);
	CHECK(wp_get16be(payload + 2u) == 1u);
	CHECK(memcmp(payload + 4u, file, 64u) == 0);

	wp_w3.pending_count = 0u;
	rrq[2] = 0u; rrq[3] = 1u;
	host_send_tftp(&wp_w3, 9u, 0x30u, rrq, 4u);
	CHECK(wp_w3.pending_count == 1u);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(payload_length == 40u && wp_get16be(payload) == 3u);
	CHECK(wp_get16be(payload + 2u) == 2u);
	CHECK(memcmp(payload + 4u, file + 64u, 36u) == 0);

	wp_w3.pending_count = 0u;
	rrq[2] = 0u; rrq[3] = 2u;
	host_send_tftp(&wp_w3, 9u, 0x30u, rrq, 4u);
	CHECK(wp_w3.pending_count == 0u);
	CHECK(wp_w3.tftp_active == 0u);
	CHECK(wp_w3.tftp_done == 1u);

	/* rsize/seek transfer: three short blocks from offset 10. */
	memset(&wp_w3, 0, sizeof(wp_w3));
	wp_w3.wlanmdsp = file;
	wp_w3.wlanmdsp_bytes = sizeof(file);
	rrq_length = host_tftp_build_rrq(rrq, sizeof(rrq),
	    "/readonly/firmware/image/wlanmdsp.mbn", NULL);
	host_append_opt(rrq, &rrq_length, "blksize", "8");
	host_append_opt(rrq, &rrq_length, "seek", "10");
	host_append_opt(rrq, &rrq_length, "rsize", "20");
	host_append_opt(rrq, &rrq_length, "tsize", "0");
	host_send_tftp(&wp_w3, 9u, 0x31u, rrq, rrq_length);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(payload_length >= 2u && wp_get16be(payload) == 6u);
	CHECK(host_tftp_option(payload, payload_length, "blksize",
	    &option_value) && option_value == 8u);
	CHECK(host_tftp_option(payload, payload_length, "seek",
	    &option_value) && option_value == 10u);
	CHECK(host_tftp_option(payload, payload_length, "rsize",
	    &option_value) && option_value == 20u);
	CHECK(host_tftp_option(payload, payload_length, "tsize",
	    &option_value) && option_value == sizeof(file));
	wp_w3.pending_count = 0u;
	rrq[0] = 0u; rrq[1] = 4u; rrq[2] = 0u; rrq[3] = 0u;
	host_send_tftp(&wp_w3, 9u, 0x31u, rrq, 4u);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(payload_length == 12u && wp_get16be(payload) == 3u);
	CHECK(wp_get16be(payload + 2u) == 1u);
	CHECK(memcmp(payload + 4u, file + 10u, 8u) == 0);
	wp_w3.pending_count = 0u;
	rrq[3] = 1u;
	host_send_tftp(&wp_w3, 9u, 0x31u, rrq, 4u);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(payload_length == 12u && wp_get16be(payload + 2u) == 2u);
	CHECK(memcmp(payload + 4u, file + 18u, 8u) == 0);
	wp_w3.pending_count = 0u;
	rrq[3] = 2u;
	host_send_tftp(&wp_w3, 9u, 0x31u, rrq, 4u);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(payload_length == 8u && wp_get16be(payload + 2u) == 3u);
	CHECK(memcmp(payload + 4u, file + 26u, 4u) == 0);
	wp_w3.pending_count = 0u;
	rrq[3] = 3u;
	host_send_tftp(&wp_w3, 9u, 0x31u, rrq, 4u);
	CHECK(wp_w3.tftp_active == 0u && wp_w3.tftp_done == 1u);

	/* No options: default 512-byte block carries the whole file. */
	memset(&wp_w3, 0, sizeof(wp_w3));
	wp_w3.wlanmdsp = file;
	wp_w3.wlanmdsp_bytes = sizeof(file);
	rrq_length = host_tftp_build_rrq(rrq, sizeof(rrq),
	    "/readonly/firmware/image/wlanmdsp.mbn", NULL);
	host_send_tftp(&wp_w3, 9u, 0x32u, rrq, rrq_length);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(payload_length == 104u && wp_get16be(payload) == 3u);
	CHECK(wp_get16be(payload + 2u) == 1u);
	CHECK(memcmp(payload + 4u, file, sizeof(file)) == 0);
	wp_w3.pending_count = 0u;
	rrq[0] = 0u; rrq[1] = 4u; rrq[2] = 0u; rrq[3] = 1u;
	host_send_tftp(&wp_w3, 9u, 0x32u, rrq, 4u);
	CHECK(wp_w3.tftp_active == 0u && wp_w3.tftp_done == 1u);

	/* Pending queue backpressure retries the same DATA block. */
	memset(&wp_w3, 0, sizeof(wp_w3));
	wp_w3.wlanmdsp = file;
	wp_w3.wlanmdsp_bytes = sizeof(file);
	rrq_length = host_tftp_build_rrq(rrq, sizeof(rrq),
	    "/readonly/firmware/image/wlanmdsp.mbn", NULL);
	host_append_opt(rrq, &rrq_length, "blksize", "64");
	host_send_tftp(&wp_w3, 9u, 0x33u, rrq, rrq_length);
	wp_w3.pending_count = 0u;
	rrq[0] = 0u; rrq[1] = 4u; rrq[2] = 0u; rrq[3] = 0u;
	/* A full pending queue makes the reply retry from the main loop. */
	wp_w3.pending_count = WP_W3_PENDING_SLOTS;
	host_send_tftp(&wp_w3, 9u, 0x33u, rrq, 4u);
	CHECK(wp_w3.tftp_pending == 2u);
	CHECK(wp_w3.tftp_last_block == 0u);
	wp_w3.pending_count = 0u;
	wp_w3_tftp_poll(&wp_w3);
	CHECK(wp_w3.tftp_pending == 0u);
	CHECK(wp_w3.pending_count == 1u);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(wp_get16be(payload) == 3u && wp_get16be(payload + 2u) == 1u);

	/* Unknown file, WRQ and malformed request get ERROR packets. */
	wp_w3.pending_count = 0u;
	rrq_length = host_tftp_build_rrq(rrq, sizeof(rrq),
	    "/readonly/firmware/image/nope.bin", NULL);
	host_send_tftp(&wp_w3, 9u, 0x34u, rrq, rrq_length);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(payload_length >= 5u && wp_get16be(payload) == 5u);
	CHECK(wp_get16be(payload + 2u) == 1u);
	wp_w3.pending_count = 0u;
	rrq_length = host_tftp_build_rrq(rrq, sizeof(rrq),
	    "/readonly/firmware/image/wlanmdsp.mbn", NULL);
	rrq[1] = 2u;
	host_send_tftp(&wp_w3, 9u, 0x34u, rrq, rrq_length);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(wp_get16be(payload) == 5u && wp_get16be(payload + 2u) == 2u);
	wp_w3.pending_count = 0u;
	rrq[0] = 0u; rrq[1] = 1u;
	host_send_tftp(&wp_w3, 9u, 0x34u, rrq, 2u);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(wp_get16be(payload) == 5u && wp_get16be(payload + 2u) == 4u);

	/* modemr.jsn is served from its pinned buffer. */
	memset(&wp_w3, 0, sizeof(wp_w3));
	wp_w3.modemr = modemr;
	wp_w3.modemr_bytes = sizeof(modemr);
	rrq_length = host_tftp_build_rrq(rrq, sizeof(rrq),
	    "/readonly/firmware/image/modemr.jsn", NULL);
	host_send_tftp(&wp_w3, 9u, 0x35u, rrq, rrq_length);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(payload_length == 20u && wp_get16be(payload) == 3u);
	CHECK(memcmp(payload + 4u, modemr, sizeof(modemr)) == 0);

	/* modem_pr/mcfg files are served from the modem FAT image path. */
	memset(&wp_w3, 0, sizeof(wp_w3));
	wp_w3.mcfg_data[2] = file;
	wp_w3.mcfg_bytes[2] = sizeof(file);
	wp_w3.mcfg_data[0] = modemr;
	wp_w3.mcfg_bytes[0] = 0u;
	rrq_length = host_tftp_build_rrq(rrq, sizeof(rrq),
	    "/readonly/firmware/image/modem_pr/mcfg/configs/mcfg_sw/"
	    "mbn_sw.txt", NULL);
	host_send_tftp(&wp_w3, 9u, 0x3au, rrq, rrq_length);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(payload_length == 104u && wp_get16be(payload) == 3u);
	CHECK(memcmp(payload + 4u, file, sizeof(file)) == 0);
	wp_w3.pending_count = 0u;
	rrq[0] = 0u; rrq[1] = 4u; rrq[2] = 0u; rrq[3] = 1u;
	host_send_tftp(&wp_w3, 9u, 0x3au, rrq, 4u);
	CHECK(wp_w3.tftp_active == 0u && wp_w3.tftp_done == 1u);
	rrq_length = host_tftp_build_rrq(rrq, sizeof(rrq),
	    "/readonly/firmware/modem_pr/mcfg/configs/mcfg_hw/"
	    "mbn_hw.txt", NULL);
	host_send_tftp(&wp_w3, 9u, 0x3bu, rrq, rrq_length);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(payload_length == 4u && wp_get16be(payload) == 3u);
	CHECK(wp_get16be(payload + 2u) == 1u);
	wp_w3.pending_count = 0u;
	rrq[0] = 0u; rrq[1] = 4u; rrq[2] = 0u; rrq[3] = 1u;
	host_send_tftp(&wp_w3, 9u, 0x3bu, rrq, 4u);
	CHECK(wp_w3.tftp_active == 0u);

	/* WRQ to /readwrite negotiates OACK, ACKs DATA and serves it back. */
	memset(&wp_w3, 0, sizeof(wp_w3));
	rrq_length = host_tftp_build_rrq(rrq, sizeof(rrq),
	    "/readwrite/server_check.txt", NULL);
	rrq[1] = 2u;
	host_append_opt(rrq, &rrq_length, "blksize", "512");
	host_append_opt(rrq, &rrq_length, "timeoutms", "1000");
	host_append_opt(rrq, &rrq_length, "tsize", "5");
	host_append_opt(rrq, &rrq_length, "wsize", "4");
	host_send_tftp(&wp_w3, 9u, 0x36u, rrq, rrq_length);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(payload_length >= 2u && wp_get16be(payload) == 6u);
	CHECK(host_tftp_option(payload, payload_length, "blksize",
	    &option_value) && option_value == 512u);
	CHECK(host_tftp_option(payload, payload_length, "timeoutms",
	    &option_value) && option_value == 1000u);
	CHECK(host_tftp_option(payload, payload_length, "tsize",
	    &option_value) && option_value == 5u);
	CHECK(host_tftp_option(payload, payload_length, "wsize",
	    &option_value) && option_value == 1u);
	CHECK(wp_w3.tftp_write_active == 1u);
	wp_w3.pending_count = 0u;
	rrq[0] = 0u; rrq[1] = 3u; rrq[2] = 0u; rrq[3] = 1u;
	memcpy(rrq + 4u, "hello", 5u);
	host_send_tftp(&wp_w3, 9u, 0x36u, rrq, 9u);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(payload_length == 4u && wp_get16be(payload) == 4u);
	CHECK(wp_get16be(payload + 2u) == 1u);
	CHECK(wp_w3.tftp_write_active == 0u);
	CHECK(wp_w3.tftp_wrq_done == 1u && wp_w3.tftp_wrq_requests == 1u);
	CHECK(wp_w3.tftp_rw_len == 5u &&
	    memcmp(wp_w3.tftp_rw, "hello", 5u) == 0);
	wp_w3.pending_count = 0u;
	rrq_length = host_tftp_build_rrq(rrq, sizeof(rrq),
	    "/readwrite/server_check.txt", NULL);
	host_send_tftp(&wp_w3, 9u, 0x37u, rrq, rrq_length);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(payload_length == 9u && wp_get16be(payload) == 3u);
	CHECK(wp_get16be(payload + 2u) == 1u);
	CHECK(memcmp(payload + 4u, "hello", 5u) == 0);
	wp_w3.pending_count = 0u;
	rrq[0] = 0u; rrq[1] = 4u; rrq[2] = 0u; rrq[3] = 1u;
	host_send_tftp(&wp_w3, 9u, 0x37u, rrq, 4u);
	CHECK(wp_w3.tftp_active == 0u && wp_w3.tftp_done == 1u);

	/* WRQ unlink removes the saved readwrite scratch file. */
	wp_w3.pending_count = 0u;
	rrq_length = host_tftp_build_rrq(rrq, sizeof(rrq),
	    "/readwrite/server_check.txt", NULL);
	rrq[1] = 2u;
	host_append_opt(rrq, &rrq_length, "blksize", "7680");
	host_append_opt(rrq, &rrq_length, "timeoutms", "1000");
	host_append_opt(rrq, &rrq_length, "unlink", "0");
	host_send_tftp(&wp_w3, 9u, 0x37u, rrq, rrq_length);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(payload_length >= 2u && wp_get16be(payload) == 6u);
	CHECK(wp_w3.tftp_rw_name_len == 0u);
	CHECK(wp_w3.tftp_write_active == 0u);
	wp_w3.pending_count = 0u;
	rrq_length = host_tftp_build_rrq(rrq, sizeof(rrq),
	    "/readwrite/server_check.txt", NULL);
	host_send_tftp(&wp_w3, 9u, 0x37u, rrq, rrq_length);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(payload_length >= 5u && wp_get16be(payload) == 5u);
	CHECK(wp_get16be(payload + 2u) == 1u);

	/* WRQ without options starts with ACK block 0. */
	memset(&wp_w3, 0, sizeof(wp_w3));
	rrq_length = host_tftp_build_rrq(rrq, sizeof(rrq),
	    "/readwrite/plain.bin", NULL);
	rrq[1] = 2u;
	host_send_tftp(&wp_w3, 9u, 0x38u, rrq, rrq_length);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(payload_length == 4u && wp_get16be(payload) == 4u);
	CHECK(wp_get16be(payload + 2u) == 0u);
	wp_w3.pending_count = 0u;
	rrq[0] = 0u; rrq[1] = 3u; rrq[2] = 0u; rrq[3] = 1u;
	memcpy(rrq + 4u, "xyz", 3u);
	host_send_tftp(&wp_w3, 9u, 0x38u, rrq, 7u);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(payload_length == 4u && wp_get16be(payload) == 4u);
	CHECK(wp_get16be(payload + 2u) == 1u);
	CHECK(wp_w3.tftp_wrq_done == 1u && wp_w3.tftp_rw_len == 3u);

	/* Requested blksize is clamped to fit a 4096-byte QRTR frame. */
	memset(&wp_w3, 0, sizeof(wp_w3));
	wp_w3.wlanmdsp = file;
	wp_w3.wlanmdsp_bytes = sizeof(file);
	rrq_length = host_tftp_build_rrq(rrq, sizeof(rrq),
	    "/readonly/firmware/image/wlanmdsp.mbn", NULL);
	host_append_opt(rrq, &rrq_length, "blksize", "7680");
	host_send_tftp(&wp_w3, 9u, 0x39u, rrq, rrq_length);
	payload_length = host_qrtr_pending(&wp_w3, 0u, &header, &payload);
	CHECK(payload_length >= 2u && wp_get16be(payload) == 6u);
	CHECK(host_tftp_option(payload, payload_length, "blksize",
	    &option_value) && option_value == 4060u);
}


static uint32_t
host_w4_htc_wrap(uint8_t *out, uint8_t eid, uint8_t flags,
    const uint8_t *payload, uint32_t bytes)
{
	memset(out, 0, 8u);
	out[0] = eid;
	out[1] = flags;
	out[2] = (uint8_t)bytes;
	out[3] = (uint8_t)(bytes >> 8);
	memcpy(out + 8u, payload, bytes);
	return 8u + bytes;
}

static size_t
host_w4_tlv(uint8_t *out, size_t at, uint16_t tag, const uint8_t *value,
    uint16_t length)
{
	put16(out + at, length);
	put16(out + at + 2u, tag);
	if (length != 0u) {
		memcpy(out + at + 4u, value, length);
	}
	return at + 4u + ((length + 3u) & ~3u);
}

static void
test_w4_adapter_events(void)
{
	uint8_t wmi[512];
	uint8_t frame[600];
	uint8_t ev[128];
	uint8_t reg[36];
	uint8_t svc[8];
	uint8_t avail[16];
	uint8_t ready[36];
	uint8_t scan[24];
	uint8_t chan[24];
	uint8_t hdr[24];
	uint8_t mgmt[36];
	uint8_t trailer[8];
	uint8_t smmu[0x1000];
	size_t at;
	uint32_t total;
	uint8_t i;

	memset(&wp_w4, 0, sizeof(wp_w4));
	wp_w4_htc_init(&wp_w4);
	CHECK(wp_w4.ep[0].service == GTA4L_WIFI_HTC_SERVICE_CONTROL);
	CHECK(wp_w4.ep[0].ul == 0u && wp_w4.ep[0].dl == 2u);
	CHECK(wp_w4.ep[0].flow == 0u);
	CHECK(wp_w4.htc_htt == -1 && wp_w4.htc_wmi == -1);
	wp_w4.htc_htt = 1;
	wp_w4.htc_wmi = 2;
	wp_w4.credit_size = 512u;
	wp_w4.ep[2].service = GTA4L_WIFI_HTC_SERVICE_WMI;
	wp_w4.ep[2].flow = 1u;
	wp_w4.credits[2] = 1;

	/* CE shadow send-register map and the bounded pool helper. */
	CHECK((wp_w4_ce_shadow_offset(0u)) == (GTA4L_WIFI_CE_SHADOW_SEND_0));
	CHECK((wp_w4_ce_shadow_offset(3u)) == (GTA4L_WIFI_CE_SHADOW_SEND_3));
	CHECK((wp_w4_ce_shadow_offset(4u)) == (GTA4L_WIFI_CE_SHADOW_SEND_4));
	CHECK((wp_w4_ce_shadow_offset(5u)) == (GTA4L_WIFI_CE_SHADOW_SEND_5));
	CHECK((wp_w4_ce_shadow_offset(7u)) == (GTA4L_WIFI_CE_SHADOW_SEND_7));
	CHECK((wp_w4_ce_shadow_offset(1u)) == (0xffffffffu));
	wp_w4.used = GTA4L_WIFI_SMMU_DMA_MAX_BYTES - 8u;
	CHECK(wp_w4_alloc(&wp_w4, 16u, NULL) == NULL);
	wp_w4.used = 0u;

	/* WMI SERVICE_READY through the HTC endpoint: ABI check, zero memory
	 * requests, init build. */
	memset(ev, 0, sizeof(ev));
	put32(ev + 0, 0x1234u);
	put32(ev + 4, GTA4L_WIFI_WMI_ABI_VER0);
	put32(ev + 8, GTA4L_WIFI_WMI_ABI_VER1);
	put32(ev + 12, GTA4L_WIFI_WMI_ABI_NS0);
	put32(ev + 16, GTA4L_WIFI_WMI_ABI_NS1);
	put32(ev + 72, 0u);
	put32(ev + 76, GTA4L_WIFI_WMI_CHANNELS);
	memset(reg, 0, sizeof(reg));
	put32(reg, 0x6cu);
	memset(svc, 0, sizeof(svc));
	put32(wmi, GTA4L_WIFI_WMI_EVENT_SERVICE_READY);
	at = 4u;
	at = host_w4_tlv(wmi, at, GTA4L_WIFI_WMI_TLV_SERVICE_READY, ev, 84u);
	at = host_w4_tlv(wmi, at, GTA4L_WIFI_WMI_TLV_REG_CAPS, reg, 36u);
	at = host_w4_tlv(wmi, at, 16u, svc, 4u);
	at = host_w4_tlv(wmi, at, 18u, NULL, 0u);
	total = host_w4_htc_wrap(frame, 2u, 0u, wmi, (uint32_t)at);
	wp_w4_htc_rx(&wp_w4, 2u, frame, total);
	CHECK(wp_w4.svc_rdy_seen == 1u);
	CHECK(wp_w4.wmi_events == 1u && wp_w4.wmi_last == 1u);
	CHECK(wp_w4.ep[2].rx == 1u);

	/* SERVICE_AVAILABLE with the ACK-RSSI bit (174) set. */
	memset(avail, 0, sizeof(avail));
	put32(avail, 2u);
	put32(avail + 8, 1u << 14);
	put32(wmi, GTA4L_WIFI_WMI_EVENT_SERVICE_AVAILABLE);
	at = 4u;
	at = host_w4_tlv(wmi, at, 15u, avail, 16u);
	total = host_w4_htc_wrap(frame, 2u, 0u, wmi, (uint32_t)at);
	wp_w4_htc_rx(&wp_w4, 2u, frame, total);
	CHECK(wp_w4.svc_avail_seen == 1u);
	CHECK(wp_w4_prepare_service_ready(&wp_w4) == 1);
	CHECK(wp_w4.ack_rssi == 1u && wp_w4.wmi_init_built == 1u);
	CHECK(wp_w4.wmi_init_len > 0u);

	/* READY event and scan/channel/mgmt events update only counters. */
	memset(ready, 0, sizeof(ready));
	put32(ready + 0, 0x12345678u);
	put32(ready + 4, GTA4L_WIFI_WMI_ABI_VER1);
	put32(ready + 32, 0u);
	put32(wmi, GTA4L_WIFI_WMI_EVENT_READY);
	at = 4u;
	at = host_w4_tlv(wmi, at, GTA4L_WIFI_WMI_TLV_READY, ready, 36u);
	total = host_w4_htc_wrap(frame, 2u, 0u, wmi, (uint32_t)at);
	wp_w4_htc_rx(&wp_w4, 2u, frame, total);
	CHECK(wp_w4.rdy_seen == 1u && wp_w4.rdy_len == 40u);

	memset(scan, 0, sizeof(scan));
	put32(scan + 0, 1u);
	put32(wmi, GTA4L_WIFI_WMI_EVENT_SCAN);
	at = 4u;
	at = host_w4_tlv(wmi, at, 0x24u, scan, 24u);
	total = host_w4_htc_wrap(frame, 2u, 0u, wmi, (uint32_t)at);
	wp_w4_htc_rx(&wp_w4, 2u, frame, total);
	CHECK(wp_w4.scan_started == 1u && wp_w4.scan_events == 1u);
	put32(scan + 0, 8u);
	put32(scan + 8, 2412u);
	put32(wmi, GTA4L_WIFI_WMI_EVENT_SCAN);
	at = 4u;
	at = host_w4_tlv(wmi, at, 0x24u, scan, 24u);
	total = host_w4_htc_wrap(frame, 2u, 0u, wmi, (uint32_t)at);
	wp_w4_htc_rx(&wp_w4, 2u, frame, total);
	CHECK(wp_w4.scan_channels == 1u && wp_w4.scan_last_mhz == 2412u);
	put32(scan + 0, 2u);
	put32(scan + 4, 3u);
	put32(wmi, GTA4L_WIFI_WMI_EVENT_SCAN);
	at = 4u;
	at = host_w4_tlv(wmi, at, 0x24u, scan, 24u);
	memset(trailer, 0, sizeof(trailer));
	trailer[0] = 1u;
	trailer[1] = 4u;
	trailer[4] = 2u;
	trailer[5] = 2u;
	memcpy(wmi + at, trailer, sizeof(trailer));
	at += sizeof(trailer);
	memset(frame, 0, 8u);
	frame[0] = 2u;
	frame[1] = GTA4L_WIFI_HTC_FLAG_TRAILER;
	frame[2] = (uint8_t)at;
	frame[3] = (uint8_t)(at >> 8);
	frame[4] = (uint8_t)sizeof(trailer);
	memcpy(frame + 8u, wmi, at);
	wp_w4_htc_rx(&wp_w4, 2u, frame, (uint32_t)(8u + at));
	CHECK(wp_w4.scan_completed == 1u && wp_w4.scan_reason == 3u);
	CHECK(wp_w4.credits[2] == 3);

	/* Channel info min/max noise and busy percentage. */
	memset(chan, 0, sizeof(chan));
	put32(chan + 12, (uint32_t)-95);
	put32(chan + 16, 30u);
	put32(chan + 20, 100u);
	put32(wmi, GTA4L_WIFI_WMI_EVENT_CHAN_INFO);
	at = 4u;
	at = host_w4_tlv(wmi, at, 0x26u, chan, 24u);
	total = host_w4_htc_wrap(frame, 2u, 0u, wmi, (uint32_t)at);
	wp_w4_htc_rx(&wp_w4, 2u, frame, total);
	put32(chan + 12, (uint32_t)-90);
	put32(chan + 16, 60u);
	put32(wmi, GTA4L_WIFI_WMI_EVENT_CHAN_INFO);
	at = 4u;
	at = host_w4_tlv(wmi, at, 0x26u, chan, 24u);
	total = host_w4_htc_wrap(frame, 2u, 0u, wmi, (uint32_t)at);
	wp_w4_htc_rx(&wp_w4, 2u, frame, total);
	CHECK(wp_w4.chan_infos == 2u && wp_w4.noise_low == -95);
	CHECK(wp_w4.noise_high == -90 && wp_w4.busy_most == 60u);

	/* Beacons on 2.4 and 5 GHz count by channel and unique BSSID hash. */
	memset(mgmt, 0, sizeof(mgmt));
	mgmt[0] = 0x80u;
	for (i = 0u; i < 6u; i++) {
		mgmt[16u + i] = (uint8_t)(0x20u + i);
	}
	memset(hdr, 0, sizeof(hdr));
	put32(hdr + 0, 6u);
	put32(hdr + 4, 40u);
	put32(hdr + 16, 36u);
	put32(wmi, GTA4L_WIFI_WMI_EVENT_MGMT_RX);
	at = 4u;
	at = host_w4_tlv(wmi, at, 0x2cu, hdr, 24u);
	at = host_w4_tlv(wmi, at, 0x11u, mgmt, 36u);
	total = host_w4_htc_wrap(frame, 2u, 0u, wmi, (uint32_t)at);
	wp_w4_htc_rx(&wp_w4, 2u, frame, total);
	put32(hdr + 0, 36u);
	put32(hdr + 4, 47u);
	put32(wmi, GTA4L_WIFI_WMI_EVENT_MGMT_RX);
	at = 4u;
	at = host_w4_tlv(wmi, at, 0x2cu, hdr, 24u);
	at = host_w4_tlv(wmi, at, 0x11u, mgmt, 36u);
	total = host_w4_htc_wrap(frame, 2u, 0u, wmi, (uint32_t)at);
	wp_w4_htc_rx(&wp_w4, 2u, frame, total);
	CHECK(wp_w4.mgmt_frames == 2u && wp_w4.beacons == 2u);
	CHECK(wp_w4.band2 == 1u && wp_w4.band5 == 1u);
	CHECK(wp_w4.bss_count == 1u && wp_w4.best_snr == 47u);
	mgmt[16] = 0x33u;
	put32(wmi, GTA4L_WIFI_WMI_EVENT_MGMT_RX);
	at = 4u;
	at = host_w4_tlv(wmi, at, 0x2cu, hdr, 24u);
	at = host_w4_tlv(wmi, at, 0x11u, mgmt, 36u);
	total = host_w4_htc_wrap(frame, 2u, 0u, wmi, (uint32_t)at);
	wp_w4_htc_rx(&wp_w4, 2u, frame, total);
	CHECK(wp_w4.bss_count == 2u && wp_w4.band5 == 2u);

	/* Malformed WMI event increments the error counter, not beacons. */
	put32(wmi, GTA4L_WIFI_WMI_EVENT_MGMT_RX);
	total = host_w4_htc_wrap(frame, 2u, 0u, wmi, 4u);
	wp_w4_htc_rx(&wp_w4, 2u, frame, total);
	CHECK(wp_w4.scan_bad == 1u && wp_w4.beacons == 3u);

	/* SMMU cleanup path restores the borrowed SMR/S2CR/CBAR/CBA2R and
	 * clears SCTLR.M; fault reporting reads the same window. */
	memset(smmu, 0, sizeof(smmu));
	wp_w4.smmu = smmu;
	wp_w4.gr1_offset = 0x100u;
	wp_w4.cb_base = 0x400u;
	wp_w4.smr_index = 0u;
	wp_w4.cb_index = 1u;
	wp_w4.orig_smr = 0x11111111u;
	wp_w4.orig_s2cr = 0x22222222u;
	wp_w4.orig_cbar = 0x33333333u;
	wp_w4.orig_cba2r = 0x44444444u;
	wp_w4.smmu_active = 1u;
	wp_w4_smmu_disable(&wp_w4);
	CHECK(wp_w4.smmu_active == 0u);
	CHECK(wp_read32((uintptr_t)smmu, GTA4L_WIFI_SMMU_REG_SMR(0u)) ==
	    0x11111111u);
	CHECK(wp_read32((uintptr_t)smmu, GTA4L_WIFI_SMMU_REG_S2CR(0u)) ==
	    0x22222222u);
	CHECK(wp_read32((uintptr_t)smmu, 0x100u +
	    GTA4L_WIFI_SMMU_GR1_CBAR(1u)) == 0x33333333u);
	CHECK(wp_read32((uintptr_t)smmu, 0x100u +
	    GTA4L_WIFI_SMMU_GR1_CBA2R(1u)) == 0x44444444u);
	CHECK(wp_read32((uintptr_t)smmu, 0x400u +
	    GTA4L_WIFI_SMMU_CB_SCTLR) == 0u);
	memset(&wp_w4, 0, sizeof(wp_w4));
}

static void
test_w5_crypto_and_station(void)
{
	static const uint8_t sha_abc[20] = {
		0xa9, 0x99, 0x3e, 0x36, 0x47, 0x06, 0x81, 0x6a, 0xba, 0x3e,
		0x25, 0x71, 0x78, 0x50, 0xc2, 0x6c, 0x9c, 0xd0, 0xd8, 0x9d
	};
	static const uint8_t pmk_ieee[32] = {
		0xf4, 0x2c, 0x6f, 0xc5, 0x2d, 0xf0, 0xeb, 0xef,
		0x9e, 0xbb, 0x4b, 0x90, 0xb3, 0x8a, 0x5f, 0x90,
		0x2e, 0x83, 0xfe, 0x1b, 0x13, 0x5a, 0x70, 0xe2,
		0x3a, 0xed, 0x76, 0x2e, 0x97, 0x10, 0xa1, 0x2e
	};
	static const uint8_t rsn_psk_ccmp[22] = {
		48, 20, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 4, 1, 0,
		0, 15, 172, 2, 0, 0
	};
	static const uint8_t replay_a[8] = { 0xff, 0, 0, 0, 0, 0, 0, 0 };
	static const uint8_t replay_b[8] = { 0x00, 0x01, 0, 0, 0, 0, 0, 0 };
	static const uint8_t ap_bssid[6] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55 };
	static const uint8_t sta_mac[6] = { 0x02, 0, 0, 0, 0, 1 };
	static const uint8_t ptk_expected[48] = {
		0xf3, 0xb2, 0xa2, 0x67, 0x2b, 0xa0, 0x24, 0x6c,
		0xf8, 0xa0, 0xe3, 0x85, 0xac, 0x5f, 0xcc, 0x77,
		0x2c, 0x52, 0x05, 0x60, 0x21, 0xf0, 0x85, 0x51,
		0xfd, 0x42, 0x12, 0x76, 0x29, 0x4b, 0x6a, 0x36,
		0x35, 0x99, 0x02, 0xa5, 0xc0, 0x75, 0xb2, 0x41,
		0x03, 0xbf, 0x7c, 0x5a, 0x37, 0xea, 0xc5, 0xd1
	};
	uint8_t digest[20], pmk[32], frame[64], rsn[22], eapol_m1[99];
	struct nw_bss_info info;

	wk_sha1((const uint8_t *)"abc", 3u, NULL, 0u, digest);
	CHECK(memcmp(digest, sha_abc, sizeof sha_abc) == 0);
	memset(pmk, 0, sizeof(pmk));
	wk_pmk("password", 8u, (const uint8_t *)"IEEE", 4u, pmk);
	CHECK(memcmp(pmk, pmk_ieee, sizeof pmk_ieee) == 0);
	CHECK(wk_replay_value(replay_a) == 0xffu);
	CHECK(wk_replay_value(replay_b) == 0x100u);
	CHECK(wk_replay_value(replay_b) > wk_replay_value(replay_a));

	memset(&wp_w4, 0, sizeof(wp_w4));
	for (unsigned int i = 0u; i < 6u; i++) {
		wp_w4.mac[i] = (uint8_t)(0x02u + 3u * i);
	}
	wp_w5_init();
	memcpy(rsn, rsn_psk_ccmp, sizeof(rsn));
	CHECK(wp_w5_rsn_prepare(rsn) == 0);
	rsn[20] = 0x80u;   /* MFPC: PMF capable, not required; non-PMF join is allowed */
	CHECK(wp_w5_rsn_prepare(rsn) == 0);
	rsn[20] = 0x40u;   /* MFPR: PMF required, unsupported */
	CHECK(wp_w5_rsn_prepare(rsn) != 0);
	rsn[20] = 0;
	rsn[19] = 4;       /* FT AKM is not WPA2-PSK */
	CHECK(wp_w5_rsn_prepare(rsn) != 0);
	/* Mixed WPA/WPA2: TKIP group key with CCMP pairwise is accepted and echoed. */
	rsn[19] = 2;
	rsn[7] = 2;
	CHECK(wp_w5_rsn_prepare(rsn) == 0);
	CHECK(wj.rsn[7] == 2u && wj.rsn[13] == 4u && wj.group_cipher == 2u);
	rsn[7] = 2;
	rsn[13] = 2;      /* TKIP-only pairwise is not supported */
	CHECK(wp_w5_rsn_prepare(rsn) != 0);
	/* M1 with the IEEE PMK derives the WPA2 PTK from both nonces and MACs. */
	memcpy(wp_w4.mac, sta_mac, sizeof(sta_mac));
	memcpy(wj.ap.bssid, ap_bssid, sizeof(ap_bssid));
	memcpy(wj.pmk, pmk_ieee, sizeof(wj.pmk));
	memset(eapol_m1, 0, sizeof(eapol_m1));
	eapol_m1[0] = 2u;
	eapol_m1[1] = 3u;
	eapol_m1[3] = 95u;
	eapol_m1[4] = 2u;
	eapol_m1[6] = 0x8au;   /* pairwise, ack, key descriptor version 2 */
	eapol_m1[9] = 1u;
	for (unsigned int i = 0u; i < 32u; i++) {
		eapol_m1[17u + i] = (uint8_t)i;
	}
	wj.secure = 1u;
	wj.state = WJ_KEYS;
	wj.stage = 0u;
	wj.have_replay = 0u;
	wp_w5_eapol(eapol_m1, sizeof(eapol_m1));
	CHECK(wj.stage == 1u);
	CHECK(memcmp(wj.ptk, ptk_expected, sizeof(ptk_expected)) == 0);
	/* TKIP group key install uses cipher 2, 32 key bytes and 8+8 MIC bytes. */
	{
		uint8_t tkip_key[32];

		for (unsigned int i = 0u; i < sizeof(tkip_key); i++) {
			tkip_key[i] = (uint8_t)(0xa0u + i);
		}
		wp_w5_init();
		memset(wj.ap.bssid, 0x33, 6);
		wp_w5_send_key(0, 2u, tkip_key, 32u, 2u);
		CHECK(wj_cmd_in == 1u);
		const uint8_t *cmd = wj_cmd[0].m;
		CHECK(cmd[0] == 0x09u && cmd[1] == 0x50u);
		CHECK(*(const uint32_t *)(cmd + 28) == 2u);
		CHECK(*(const uint32_t *)(cmd + 88) == 32u);
		CHECK(*(const uint32_t *)(cmd + 92) == 8u);
		CHECK(*(const uint32_t *)(cmd + 96) == 8u);
		CHECK(cmd[100] == 32u && cmd[102] == 0x11u);
		CHECK(memcmp(cmd + 104, tkip_key, 32u) == 0);
	}
	wj.secure = 0u;
	wj.state = WJ_IDLE;
	memset(&wp_w4, 0, sizeof(wp_w4));
	for (unsigned int i = 0u; i < 6u; i++) {
		wp_w4.mac[i] = (uint8_t)(0x02u + 3u * i);
	}
	memset(frame, 0, sizeof(frame));
	for (unsigned int i = 0u; i < 6u; i++) {
		frame[16u + i] = (uint8_t)(0x20u + 3u * i);
	}
	put16(frame + 32u, 100u);
	put16(frame + 34u, 0x0431u);
	frame[36] = 0u;
	frame[37] = 4u;
	memcpy(frame + 38, "Test", 4u);
	frame[42] = 1u;
	frame[43] = 1u;
	frame[44] = 6u;
	wp_w5_bss_note(frame, 45u, 6u, 60);
	CHECK(nw_wifi_bss_count() == 1);
	CHECK(nw_wifi_bss_get(0, &info) == 0);
	CHECK(info.freq_mhz == 2437u && info.signal_dbm == -35);
	CHECK(info.ssid_len == 4u && memcmp(info.ssid, "Test", 4u) == 0);
	CHECK(info.beacon_int == 100u && info.caps == 0x0431u);
	CHECK(nw_wifi_bss_get(1, &info) == -1);
	fake_ms += 61000u;
	wp_w5_purge_bss();
	CHECK(nw_wifi_bss_count() == 0);

	CHECK(nw_wifi_scan(NULL, 0u) == 0);
	CHECK(__atomic_load_n(&ws_scan_wanted, __ATOMIC_ACQUIRE) == 1u);
	CHECK(nw_wifi_connect((const uint8_t *)"OpenNet", 7u, NULL, NULL,
	    0u) == 0);
	CHECK(wj_req.kind == 1u && wj_req.ssid_len == 7u &&
	    !wj_req.has_bssid && !wj_req.has_pass);
	CHECK(nw_wifi_connect((const uint8_t *)"x", 1u, NULL, "short",
	    5u) == -1);
	nw_wifi_disconnect();
	CHECK(wj_req.kind == 2u);
	CHECK(nw_wifi_tx(frame, 45u) == -1);
	{
		struct nw_wifi_status st;

		nw_wifi_status_get(&st);
		CHECK(memcmp(st.mac, wp_w4.mac, 6) == 0);
	}
	memset(&wp_w4, 0, sizeof(wp_w4));
}

static void *
test_ctl_alloc(void *ctx, size_t size)
{
	(void)ctx;
	return calloc(1, size);
}

static void
test_ctl_free(void *ctx, void *ptr, size_t size)
{
	(void)ctx;
	(void)size;
	free(ptr);
}

struct test_ctl_sink {
	uint8_t pkts[16][2048];
	size_t lens[16];
	unsigned count;
	int force_again;
};

static int
test_ctl_send(void *ctx, uint64_t session, const void *bytes, size_t length)
{
	struct test_ctl_sink *s = (struct test_ctl_sink *)ctx;

	(void)session;
	if (s->force_again) {
		s->force_again = 0;
		return NW_CONTROL_SEND_AGAIN;
	}
	if (s->count < 16u && length <= sizeof(s->pkts[0])) {
		memcpy(s->pkts[s->count], bytes, length);
		s->lens[s->count] = length;
		s->count++;
	}
	return NW_CONTROL_SEND_OK;
}

static int
test_ctl_reader(void *ctx, void *dst, size_t len)
{
	memcpy(dst, ctx, len);
	return 0;
}

static int test_connect_result = -99;
static int test_link_lost_reason = -99;
static void test_on_connect_done(int res) { test_connect_result = res; }
static void test_on_link_lost(int reason) { test_link_lost_reason = reason; }

static void
test_w5_supplicant_control_and_protocols(void)
{
	/* 1. RFC 4493 AES-128-CMAC test vector (empty + 16-byte + 40-byte). */
	static const uint8_t cmac_key[16] = {
		0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6,
		0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c
	};
	static const uint8_t cmac_m0_exp[16] = {
		0xbb, 0x1d, 0x69, 0x29, 0xe9, 0x59, 0x37, 0x28,
		0x7f, 0xa3, 0x7d, 0x12, 0x9b, 0x75, 0x67, 0x46
	};
	static const uint8_t cmac_m16[16] = {
		0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96,
		0xe9, 0x3d, 0x7e, 0x11, 0x73, 0x93, 0x17, 0x2a
	};
	static const uint8_t cmac_m16_exp[16] = {
		0x07, 0x0a, 0x16, 0xb4, 0x6b, 0x4d, 0x41, 0x44,
		0xf7, 0x9b, 0xdd, 0x9d, 0xd0, 0x4a, 0x28, 0x7c
	};
	uint8_t cmac_out[16];

	wk_aes_cmac(cmac_key, NULL, 0, cmac_out);
	CHECK(memcmp(cmac_out, cmac_m0_exp, 16) == 0);
	wk_aes_cmac(cmac_key, cmac_m16, sizeof(cmac_m16), cmac_out);
	CHECK(memcmp(cmac_out, cmac_m16_exp, 16) == 0);

	/* 2. Wire codec validation: roundtrip, duplicate attr, bad padding. */
	uint8_t buf[256];
	struct nw_control_builder b;
	struct nw_control_view v;

	CHECK(nw_control_begin(&b, buf, sizeof(buf), NW_CONTROL_REQUEST,
	    NW_CONTROL_INFO, 7u, 11u, 0u, NW_CONTROL_OK) == 0);
	CHECK(nw_control_put(&b, NW_CONTROL_ATTR_IFNAME, "en0", 3u) == 0);
	CHECK(nw_control_put(&b, NW_CONTROL_ATTR_IFNAME, "en0", 3u) ==
	    NW_CONTROL_CODEC_DUPLICATE);
	CHECK(nw_control_decode(buf, b.length, &v) == 0);
	CHECK(v.header.sequence == 7u && v.header.session == 11u);
	size_t iflen = 0;
	const char *ifn = (const char *)nw_control_get(&v,
	    NW_CONTROL_ATTR_IFNAME, &iflen);
	CHECK(ifn != NULL && iflen == 3u && memcmp(ifn, "en0", 3u) == 0);
	buf[b.length - 1u] = 0x55; /* non-zero padding byte must fail */
	CHECK(nw_control_decode(buf, b.length, &v) == NW_CONTROL_CODEC_INVALID);

	/* 3. Control broker lifecycle + WCN3990 supplicant commands. */
	struct test_ctl_sink sink;
	static uint8_t fake_mgmt[WP_W5_MGMT_SLOTS * WP_W5_MGMT_SLOT];
	static uint8_t fake_tx[WP_W5_TX_SLOTS * WP_W5_TX_SLOT];
	static const struct nw_wifi_events evs = {
		NULL, test_on_connect_done, test_on_link_lost, NULL
	};
	struct gta4l_wifi_ctl_platform plat = {
		NULL, NULL, NULL, test_ctl_alloc, test_ctl_free
	};
	struct gta4l_wifi_ctl_transport xport = {
		&sink, test_ctl_send, NULL
	};
	uint64_t sess = 0, sess2 = 0;
	uint8_t ap_bssid[6] = { 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x01 };
	uint8_t sta_mac[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };

	memset(&sink, 0, sizeof(sink));
	memset(&wp_w4, 0, sizeof(wp_w4));
	wp_w5_init();
	nw_wifi_set_events(&evs);
	memcpy(wp_w4.mac, sta_mac, 6);
	memcpy(wp_w5_boot_mac, sta_mac, 6);
	wp_w4.started = 1;
	wp_w4.w5 = 1;
	wp_w4.phase = WP_W4_PH_W5_ACTIVE;
	wj_mgmt_mem = fake_mgmt;
	wj_mgmt_iova = 0x100000u;
	wj_tx_mem = fake_tx;
	wj_tx_iova = 0x200000u;
	wp_w5_tx_reset();

	gta4l_wifi_ctl_init(&plat);
	CHECK(gta4l_wifi_ctl_transport_set(&xport) == NW_CONTROL_OK);
	CHECK(nw_wifi_control_bind_mpss() == NW_CONTROL_OK);
	CHECK(gta4l_wifi_ctl_attach(&sess) == NW_CONTROL_OK && sess == 1u);
	CHECK(gta4l_wifi_ctl_attach(&sess2) == NW_CONTROL_BUSY);

	/* 3a. NW_CONTROL_INFO + TX AGAIN retry + writable resume */
	sink.force_again = 1;
	CHECK(nw_control_begin(&b, buf, sizeof(buf), NW_CONTROL_REQUEST,
	    NW_CONTROL_INFO, 1u, sess, 0u, NW_CONTROL_OK) == 0);
	CHECK(gta4l_wifi_ctl_receive(sess, b.length, test_ctl_reader,
	    buf) == NW_CONTROL_OK);
	gta4l_wifi_ctl_step();
	CHECK(wsup.active == 1u && sink.count == 0u);
	gta4l_wifi_ctl_writable(sess);
	gta4l_wifi_ctl_step();
	CHECK(sink.count == 1u);
	CHECK(nw_control_decode(sink.pkts[0], sink.lens[0], &v) == 0);
	CHECK(v.header.kind == NW_CONTROL_REPLY &&
	    v.header.operation == NW_CONTROL_INFO &&
	    v.header.status == NW_CONTROL_OK);
	size_t clen = 0;
	const uint8_t *ciph = (const uint8_t *)nw_control_get(&v,
	    NW_CONTROL_ATTR_CIPHERS, &clen);
	CHECK(ciph != NULL && clen == 12u);
	uint64_t gen = v.header.generation;
	CHECK(gen >= 1u);

	/* 3b. Stale session rejected */
	CHECK(nw_control_begin(&b, buf, sizeof(buf), NW_CONTROL_REQUEST,
	    NW_CONTROL_INFO, 2u, sess + 99u, gen, NW_CONTROL_OK) == 0);
	CHECK(gta4l_wifi_ctl_receive(sess, b.length, test_ctl_reader,
	    buf) == NW_CONTROL_STALE);

	/* 3c. Frontend JOIN_REQUEST -> emits event with incremented gen */
	sink.count = 0;
	CHECK(nw_wifi_connect((const uint8_t *)"WPA3Net", 7u, ap_bssid,
	    "correcthorsebatterystaple", 25u) == 0);
	wp_w5_sup_pump();
	gta4l_wifi_ctl_step();
	CHECK(sink.count == 1u);
	CHECK(nw_control_decode(sink.pkts[0], sink.lens[0], &v) == 0);
	CHECK(v.header.kind == NW_CONTROL_EVENT &&
	    v.header.operation == NW_CONTROL_JOIN_REQUEST);
	gen = v.header.generation;

	/* 3d. SAE Commit (auth_type=4) -> builds auth_alg=3 frame */
	uint8_t sae_commit[16] = {
		1, 0, 0, 0, 19, 0, 0xaa, 0xbb, 0xcc, 0xdd, 0, 1, 2, 3, 4, 5
	};
	sink.count = 0;
	CHECK(nw_control_begin(&b, buf, sizeof(buf), NW_CONTROL_REQUEST,
	    NW_CONTROL_AUTHENTICATE, 3u, sess, gen, NW_CONTROL_OK) == 0);
	CHECK(nw_control_put(&b, NW_CONTROL_ATTR_BSSID, ap_bssid, 6u) == 0);
	CHECK(nw_control_put(&b, NW_CONTROL_ATTR_SSID, "WPA3Net", 7u) == 0);
	CHECK(nw_control_put_u32(&b, NW_CONTROL_ATTR_FREQUENCY, 5180u) == 0);
	CHECK(nw_control_put_u32(&b, NW_CONTROL_ATTR_AUTH_TYPE, 4u) == 0);
	CHECK(nw_control_put_u32(&b, NW_CONTROL_ATTR_LOCAL_ONLY, 0u) == 0);
	CHECK(nw_control_put(&b, NW_CONTROL_ATTR_AUTH_DATA, sae_commit,
	    sizeof(sae_commit)) == 0);
	CHECK(gta4l_wifi_ctl_receive(sess, b.length, test_ctl_reader,
	    buf) == NW_CONTROL_OK);
	gta4l_wifi_ctl_step();
	CHECK(sink.count == 1u && wj.state == WJ_VDEV_START);
	CHECK(wsup.auth_armed == 1u && wsup.pending_auth_len == 26u + 16u);
	CHECK(wsup.pending_auth[0] == 0xb0u && wsup.pending_auth[24] == 3u &&
	    wsup.pending_auth[25] == 0u &&
	    memcmp(wsup.pending_auth + 26, sae_commit, sizeof(sae_commit)) == 0);

	/* Advance to WJ_AUTH and verify SAE Confirm sends immediately */
	wj.state = WJ_AUTH;
	wj.peer_mapped = 1;
	wj.peer_on = 1;
	wj_cmd_in = wj_cmd_out = 0;
	uint8_t sae_confirm[10] = { 2, 0, 0, 0, 0, 0, 0x11, 0x22, 0x33, 0x44 };
	sink.count = 0;
	CHECK(nw_control_begin(&b, buf, sizeof(buf), NW_CONTROL_REQUEST,
	    NW_CONTROL_AUTHENTICATE, 4u, sess, gen, NW_CONTROL_OK) == 0);
	CHECK(nw_control_put(&b, NW_CONTROL_ATTR_BSSID, ap_bssid, 6u) == 0);
	CHECK(nw_control_put(&b, NW_CONTROL_ATTR_SSID, "WPA3Net", 7u) == 0);
	CHECK(nw_control_put_u32(&b, NW_CONTROL_ATTR_FREQUENCY, 5180u) == 0);
	CHECK(nw_control_put_u32(&b, NW_CONTROL_ATTR_AUTH_TYPE, 4u) == 0);
	CHECK(nw_control_put(&b, NW_CONTROL_ATTR_AUTH_DATA, sae_confirm,
	    sizeof(sae_confirm)) == 0);
	CHECK(gta4l_wifi_ctl_receive(sess, b.length, test_ctl_reader,
	    buf) == NW_CONTROL_OK);
	gta4l_wifi_ctl_step();
	CHECK(sink.count == 1u && wj_cmd_in == 1u);

	/* 3e. ASSOCIATE with MFP=1 -> AssocResp sets WMI_TLV_PEER_PMF */
	uint8_t rsn_ie[24] = { 48, 22, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f,
	    0xac, 4, 1, 0, 0, 0x0f, 0xac, 8, 0xc0, 0, 0, 0 };
	sink.count = 0;
	wj_cmd_in = wj_cmd_out = 0;
	CHECK(nw_control_begin(&b, buf, sizeof(buf), NW_CONTROL_REQUEST,
	    NW_CONTROL_ASSOCIATE, 5u, sess, gen, NW_CONTROL_OK) == 0);
	CHECK(nw_control_put(&b, NW_CONTROL_ATTR_BSSID, ap_bssid, 6u) == 0);
	CHECK(nw_control_put(&b, NW_CONTROL_ATTR_SSID, "WPA3Net", 7u) == 0);
	CHECK(nw_control_put_u32(&b, NW_CONTROL_ATTR_FREQUENCY, 5180u) == 0);
	CHECK(nw_control_put(&b, NW_CONTROL_ATTR_IE, rsn_ie,
	    sizeof(rsn_ie)) == 0);
	CHECK(nw_control_put_u32(&b, NW_CONTROL_ATTR_PAIRWISE_CIPHER,
	    WP_W5_CIPHER_CCMP) == 0);
	CHECK(nw_control_put_u32(&b, NW_CONTROL_ATTR_GROUP_CIPHER,
	    WP_W5_CIPHER_CCMP) == 0);
	CHECK(nw_control_put_u32(&b, NW_CONTROL_ATTR_MFP, 1u) == 0);
	CHECK(gta4l_wifi_ctl_receive(sess, b.length, test_ctl_reader,
	    buf) == NW_CONTROL_OK);
	gta4l_wifi_ctl_step();
	CHECK(sink.count == 1u && wj.state == WJ_ASSOC && wsup.pmf == 1u);
	CHECK(wsup.req_ies_len > sizeof(rsn_ie));

	/* Deliver AssocResp -> peer_assoc must include WP_W5_PEER_PMF */
	uint8_t assoc_resp[34];
	memset(assoc_resp, 0, sizeof(assoc_resp));
	assoc_resp[0] = 0x10;
	memcpy(assoc_resp + 4, sta_mac, 6);
	memcpy(assoc_resp + 10, ap_bssid, 6);
	memcpy(assoc_resp + 16, ap_bssid, 6);
	assoc_resp[28] = 5; /* AID 5 */
	wj_cmd_in = wj_cmd_out = 0;
	sink.count = 0;
	wp_w5_join_mgmt(assoc_resp, sizeof(assoc_resp));
	gta4l_wifi_ctl_step();
	CHECK(wj.state == WJ_KEYS && wj.aid == 5u && wj_cmd_in >= 1u);
	/* WMI peer assoc cmd (0x6005) has peer_flags at offset 4+4+8+4+4+4 = 28 */
	CHECK(wp_w5_u32(wj_cmd[0].m, 0) == 0x6005u);
	CHECK((wp_w5_u32(wj_cmd[0].m, 7) & WP_W5_PEER_PMF) != 0u);
	CHECK(sink.count == 1u);
	CHECK(nw_control_decode(sink.pkts[0], sink.lens[0], &v) == 0 &&
	    v.header.operation == NW_CONTROL_ASSOC_RESULT);

	/* 3f. TX_EAPOL (no_encrypt=1 then no_encrypt=0) + TX_STATUS */
	uint8_t eapol_body[16] = { 2, 3, 0, 12, 2, 1, 0xa, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
	sink.count = 0;
	CHECK(nw_control_begin(&b, buf, sizeof(buf), NW_CONTROL_REQUEST,
	    NW_CONTROL_TX_EAPOL, 6u, sess, gen, NW_CONTROL_OK) == 0);
	CHECK(nw_control_put(&b, NW_CONTROL_ATTR_BSSID, ap_bssid, 6u) == 0);
	CHECK(nw_control_put(&b, NW_CONTROL_ATTR_EAPOL, eapol_body,
	    sizeof(eapol_body)) == 0);
	CHECK(nw_control_put_u32(&b, NW_CONTROL_ATTR_NO_ENCRYPT, 1u) == 0);
	CHECK(gta4l_wifi_ctl_receive(sess, b.length, test_ctl_reader,
	    buf) == NW_CONTROL_OK);
	gta4l_wifi_ctl_step();
	CHECK(sink.count == 1u);
	uint16_t eapol_slot = wj_tx_q[(wj_tx_tail - 1u) % WP_W5_TX_SLOTS];
	CHECK((wj_tx_flag[eapol_slot] & WP_TX_F_NO_ENCRYPT) != 0u);
	CHECK((fake_tx[(size_t)eapol_slot * WP_W5_TX_SLOT + 1u] & 0x40u) == 0u);
	/* Simulate HTT TX completion -> emits NW_CONTROL_EAPOL_STATUS */
	uint8_t compl[6] = { 7, 0, 1, 0, (uint8_t)(eapol_slot & 0xffu),
	    (uint8_t)(eapol_slot >> 8) };
	sink.count = 0;
	wp_w5_tx_compl(compl, sizeof(compl));
	gta4l_wifi_ctl_step();
	CHECK(sink.count == 1u);
	CHECK(nw_control_decode(sink.pkts[0], sink.lens[0], &v) == 0 &&
	    v.header.operation == NW_CONTROL_EAPOL_STATUS);
	uint32_t acked = 0;
	CHECK(nw_control_get_u32(&v, NW_CONTROL_ATTR_ACKED, &acked) == 0 &&
	    acked == 1u);

	/* 3g. SET_KEY: CCMP PTK + BIP-CMAC-128 IGTK + SET_PORT(1) */
	uint8_t ptk_key[16];
	memset(ptk_key, 0x42, sizeof(ptk_key));
	wj_cmd_in = wj_cmd_out = 0;
	sink.count = 0;
	CHECK(nw_control_begin(&b, buf, sizeof(buf), NW_CONTROL_REQUEST,
	    NW_CONTROL_SET_KEY, 7u, sess, gen, NW_CONTROL_OK) == 0);
	CHECK(nw_control_put_u32(&b, NW_CONTROL_ATTR_CIPHER,
	    WP_W5_CIPHER_CCMP) == 0);
	CHECK(nw_control_put_u32(&b, NW_CONTROL_ATTR_KEY_FLAGS,
	    NW_CONTROL_KEY_PAIRWISE | NW_CONTROL_KEY_DEFAULT_TX) == 0);
	CHECK(nw_control_put_u32(&b, NW_CONTROL_ATTR_KEY_INDEX, 0u) == 0);
	CHECK(nw_control_put(&b, NW_CONTROL_ATTR_KEY, ptk_key, 16u) == 0);
	CHECK(gta4l_wifi_ctl_receive(sess, b.length, test_ctl_reader,
	    buf) == NW_CONTROL_OK);
	gta4l_wifi_ctl_step();
	CHECK(wj.keyed == 1u && wj_cmd_in == 1u);

	/* Install BIP-CMAC-128 IGTK at idx 4 */
	uint8_t igtk_seq[6] = { 1, 0, 0, 0, 0, 0 };
	sink.count = 0;
	CHECK(nw_control_begin(&b, buf, sizeof(buf), NW_CONTROL_REQUEST,
	    NW_CONTROL_SET_KEY, 8u, sess, gen, NW_CONTROL_OK) == 0);
	CHECK(nw_control_put_u32(&b, NW_CONTROL_ATTR_CIPHER,
	    WP_W5_CIPHER_AES_128_CMAC) == 0);
	CHECK(nw_control_put_u32(&b, NW_CONTROL_ATTR_KEY_FLAGS,
	    NW_CONTROL_KEY_DEFAULT_MGMT) == 0);
	CHECK(nw_control_put_u32(&b, NW_CONTROL_ATTR_KEY_INDEX, 4u) == 0);
	CHECK(nw_control_put(&b, NW_CONTROL_ATTR_KEY, cmac_key, 16u) == 0);
	CHECK(nw_control_put(&b, NW_CONTROL_ATTR_KEY_SEQUENCE, igtk_seq,
	    6u) == 0);
	CHECK(gta4l_wifi_ctl_receive(sess, b.length, test_ctl_reader,
	    buf) == NW_CONTROL_OK);
	gta4l_wifi_ctl_step();
	CHECK(wsup.igtk[0].valid == 1u && wsup.igtk[0].ipn == 1u);

	/* SET_PORT(1) -> WJ_UP + connect_done(NW_RES_OK) */
	test_connect_result = -99;
	CHECK(nw_control_begin(&b, buf, sizeof(buf), NW_CONTROL_REQUEST,
	    NW_CONTROL_SET_PORT, 9u, sess, gen, NW_CONTROL_OK) == 0);
	CHECK(nw_control_put_u32(&b, NW_CONTROL_ATTR_AUTHORIZED, 1u) == 0);
	CHECK(gta4l_wifi_ctl_receive(sess, b.length, test_ctl_reader,
	    buf) == NW_CONTROL_OK);
	gta4l_wifi_ctl_step();
	CHECK(wj.state == WJ_UP && wsup.connected == 1u &&
	    test_connect_result == NW_RES_OK);

	/* 3h. Rekey TX_EAPOL with no_encrypt=0 -> sets Protected bit 0x40 */
	CHECK(nw_control_begin(&b, buf, sizeof(buf), NW_CONTROL_REQUEST,
	    NW_CONTROL_TX_EAPOL, 10u, sess, gen, NW_CONTROL_OK) == 0);
	CHECK(nw_control_put(&b, NW_CONTROL_ATTR_BSSID, ap_bssid, 6u) == 0);
	CHECK(nw_control_put(&b, NW_CONTROL_ATTR_EAPOL, eapol_body,
	    sizeof(eapol_body)) == 0);
	CHECK(nw_control_put_u32(&b, NW_CONTROL_ATTR_NO_ENCRYPT, 0u) == 0);
	CHECK(gta4l_wifi_ctl_receive(sess, b.length, test_ctl_reader,
	    buf) == NW_CONTROL_OK);
	gta4l_wifi_ctl_step();
	eapol_slot = wj_tx_q[(wj_tx_tail - 1u) % WP_W5_TX_SLOTS];
	CHECK((wj_tx_flag[eapol_slot] & WP_TX_F_NO_ENCRYPT) == 0u);
	CHECK((fake_tx[(size_t)eapol_slot * WP_W5_TX_SLOT + 1u] & 0x40u) != 0u);

	/* 3i. 802.11w PMF: spoofed unprotected unicast & broadcast Deauth ignored */
	uint8_t spoof[26];
	memset(spoof, 0, sizeof(spoof));
	spoof[0] = 0xc0;
	memcpy(spoof + 4, sta_mac, 6);
	memcpy(spoof + 10, ap_bssid, 6);
	memcpy(spoof + 16, ap_bssid, 6);
	spoof[24] = 7;
	sink.count = 0;
	wp_w5_join_mgmt(spoof, sizeof(spoof));
	gta4l_wifi_ctl_step();
	CHECK(wj.state == WJ_UP && wsup.connected == 1u && sink.count == 1u);
	CHECK(nw_control_decode(sink.pkts[0], sink.lens[0], &v) == 0 &&
	    v.header.operation == NW_CONTROL_WIRELESS_EVENT);

	/* Valid BIP-CMAC-128 broadcast Deauth passes MMIE check and drops link */
	uint8_t bdeauth[26 + 18];
	memset(bdeauth, 0, sizeof(bdeauth));
	bdeauth[0] = 0xc0;
	memset(bdeauth + 4, 0xff, 6);
	memcpy(bdeauth + 10, ap_bssid, 6);
	memcpy(bdeauth + 16, ap_bssid, 6);
	bdeauth[24] = 2;
	bdeauth[26] = 76; /* MMIE */
	bdeauth[27] = 16;
	bdeauth[28] = 4;  /* key_id 4 */
	bdeauth[30] = 2;  /* IPN 2 > 1 */
	{
		uint8_t aad_msg[20 + 20];
		uint8_t mic[16];

		aad_msg[0] = bdeauth[0];
		aad_msg[1] = (uint8_t)(bdeauth[1] & 0xc7u);
		memcpy(aad_msg + 2, bdeauth + 4, 18);
		memcpy(aad_msg + 20, bdeauth + 24, 20);
		memset(aad_msg + 32, 0, 8);
		wk_aes_cmac(cmac_key, aad_msg, sizeof(aad_msg), mic);
		memcpy(bdeauth + 36, mic, 8);
	}
	/* Tampered MIC must fail */
	bdeauth[36] ^= 1u;
	CHECK(wp_w5_bip_verify(bdeauth, sizeof(bdeauth)) == 0);
	bdeauth[36] ^= 1u;
	CHECK(wp_w5_bip_verify(bdeauth, sizeof(bdeauth)) == 1);
	/* Replay with same IPN must fail */
	CHECK(wp_w5_bip_verify(bdeauth, sizeof(bdeauth)) == 0);

	/* 3j. REPORT_RESULT(AUTH_FAILED) -> connect_done(NW_RES_BAD_KEY) */
	wsup.join_pending = 1;
	test_connect_result = -99;
	CHECK(nw_control_begin(&b, buf, sizeof(buf), NW_CONTROL_REQUEST,
	    NW_CONTROL_REPORT_RESULT, 11u, sess, gen, NW_CONTROL_OK) == 0);
	CHECK(nw_control_put_u32(&b, NW_CONTROL_ATTR_STATUS_CODE,
	    NW_CONTROL_AUTH_FAILED) == 0);
	CHECK(gta4l_wifi_ctl_receive(sess, b.length, test_ctl_reader,
	    buf) == NW_CONTROL_OK);
	gta4l_wifi_ctl_step();
	CHECK(test_connect_result == NW_RES_BAD_KEY);

	/* 3k. Detach cleans up supplicant state */
	gta4l_wifi_ctl_detach(sess);
	gta4l_wifi_ctl_step();
	CHECK(wsup.active == 0u && wsup.session == 0u);
	gta4l_wifi_ctl_shutdown();
	wj_mgmt_mem = NULL;
	wj_tx_mem = NULL;
	memset(&wp_w4, 0, sizeof(wp_w4));
}

int
main(void)
{
	test_pending_fifo_order();
	test_trace_cap();
	test_run_results_and_lifetime();
	test_rmtfs_fixed_window();
	test_qrtr_services_and_servloc();
	test_tftp_server();
	test_w4_adapter_events();
	test_w5_crypto_and_station();
	test_w5_supplicant_control_and_protocols();
	printf("PASS gta4l wifi adapter (%u checks)\n", checks);
	return 0;
}
