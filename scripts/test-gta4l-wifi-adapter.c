/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host regressions for the actual W3 adapter in Gta4lWifiMpss.c. */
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

vm_offset_t
ml_io_map(vm_offset_t address, vm_size_t size)
{
	(void)address;
	(void)size;
	return 0;
}

vm_offset_t
ml_io_map_unmappable(vm_offset_t address, vm_size_t size,
    unsigned int flags)
{
	(void)address;
	(void)size;
	(void)flags;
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
	CHECK(log_qrtr_rx == 48u);
	CHECK(log_qrtr_done == 48u);
	CHECK(flush_calls == 0u);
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
	fake_sleep_step = 1000u;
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

int
main(void)
{
	test_pending_fifo_order();
	test_trace_cap();
	test_run_results_and_lifetime();
	printf("PASS gta4l wifi adapter (%u checks)\n", checks);
	return 0;
}
