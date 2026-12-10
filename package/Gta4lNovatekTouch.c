// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// gta4l Novatek NT36523 touch driver.
//
// The controller sits on the shared QUP SE0 SPI block (mode 3) and speaks the
// NT36xxx page protocol: a 0xff page-select write, then a one-byte command
// with the low address, with one dummy byte before read data. The panel
// firmware is a Samsung `novatek_ts_fw_<panel>.bin` package; the boot
// sequence, partition headers and 65-byte frame layout follow the tested
// Linux nt36523 SPI driver for the same tablet tree. No GPL code is copied.
//
// "gta4l-touch-nt-hid=1" runs the driver: identify, download the selected
// panel image, boot the firmware, poll the event buffer and publish contacts
// through the same weak HID ring the Himax glue uses. "gta4l-touch-nt=1"
// keeps the staged diagnostic: it reports one line and the caller panics.

#include <sys/types.h>
#include <pexpert/pexpert.h>
#include <kern/debug.h>
#include <kern/thread.h>
#include <machine/machine_routines.h>
#include <string.h>
#include <vm/vm_kern.h>

#include "GeniSpi.h"
#include "Gta4lNovatekPanels.h"
#include "Gta4lNovatekFrame.h"
#include "Gta4lTouchFirmware.h"

/* Board copy of the touch-firmware container (Gta4lEmmcBlock.cpp). */
extern int gta4l_emmc_touch_firmware(const char *name,
    const uint8_t **blob, uint32_t *bytes);
extern int gta4l_emmc_touch_firmware_panel(char *out, size_t size);

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void IODelay(unsigned int microseconds);
extern void IOSleep(unsigned int milliseconds);
extern void IOLog(const char *format, ...);
extern int snprintf(char *buffer, size_t size, const char *format, ...);

#define NT_ARG "gta4l-touch-nt"
#define NT_HID_ARG "gta4l-touch-nt-hid"
#define NT_PANEL_ARG "gta4l-touch-nt-panel"

#define NT_GCC_VOTE_PHYS 0x01479000u
#define NT_GCC_BRANCH_PHYS 0x0141F000u
#define NT_TLMM_WEST_PHYS 0x00500000u
#define NT_QUP_WRAP_PHYS 0x04AC0000u
#define NT_QUP_SE0_PHYS 0x04A80000u

#define NT_GCC_VOTE_OFF 0x00Cu
#define NT_GCC_GPLL0_OFF 0x000u
#define NT_GCC_HALT_M_AHB 0x004u
#define NT_GCC_HALT_S_AHB 0x008u
#define NT_GCC_HALT_CORE 0x00Cu
#define NT_GCC_HALT_CORE_2X 0x014u
#define NT_GCC_HALT_SE0 0x144u
#define NT_GCC_RCG_CMD 0x148u
#define NT_GCC_RCG_CFG 0x14Cu
#define NT_GCC_CBCR_CLK_OFF (1u << 31)
#define NT_GCC_CBCR_NOC_FSM_MASK (7u << 28)
#define NT_GCC_CBCR_FSM_ON (1u << 29)
#define NT_GCC_CBCR_HWCG (1u << 1)
#define NT_GCC_VOTE_M_AHB (1u << 6)
#define NT_GCC_VOTE_S_AHB (1u << 7)
#define NT_GCC_VOTE_CORE (1u << 8)
#define NT_GCC_VOTE_CORE_2X (1u << 9)
#define NT_GCC_VOTE_SE0 (1u << 10)

#define NT_TLMM_CTL(pin) (0x1000u * (pin))
#define NT_TLMM_CTL_MUX_QUP0 0x004u
#define NT_TLMM_CTL_MUX_GPIO 0x000u
#define NT_TLMM_CTL_PULL_UP 0x003u
#define NT_TLMM_IO(pin) ((0x1000u * (pin)) + 0x4u)
#define NT_TLMM_INTR_CFG(pin) ((0x1000u * (pin)) + 0x8u)
#define NT_TLMM_INTR_STATUS(pin) ((0x1000u * (pin)) + 0xCu)
#define NT_TLMM_INTR_RAW_STATUS (1u << 4)
#define NT_TLMM_INTR_POLARITY_HIGH (1u << 1)
#define NT_TLMM_INTR_DETECT_FALLING (2u << 2)
#define NT_TLMM_INTR_TARGET_KPSS (3u << 5)
#define NT_TLMM_INTR_EDGE_FALLING \
	(NT_TLMM_INTR_RAW_STATUS | NT_TLMM_INTR_DETECT_FALLING | \
	NT_TLMM_INTR_POLARITY_HIGH | NT_TLMM_INTR_TARGET_KPSS)

#define NT_SPI_HZ 10000000u
#define NT_SCLK_HZ 19200000u
#define NT_SPI_MODE 3u
#define NT_IRQ_GPIO 80u

/* NT36523 page protocol. */
#define NT_REG_PAGE 0xffu
#define NT_SPI_WRITE_MASK 0x80u
#define NT_SPI_READ_MASK 0x7fu
#define NT_SPI_DUMMY_BYTES 1u
#define NT_XFER_MAX 4096u
#define NT_PAGE_CHUNK 4096u

/* NT36523 register facts (vendor and tested Linux driver). */
#define NT_ENG_RST_ADDR 0x7fff80u
#define NT_CHIP_ID_ADDR 0x3f004u
#define NT_CHIP_ID_LEN 6u
#define NT_SWRST_N8_ADDR 0x3f0feu
#define NT_SPI_RD_FAST_ADDR 0x3f310u
#define NT_BOOT_RDY_ADDR 0x3f10du
#define NT_TX_AUTO_COPY_ADDR 0x3f7e8u
#define NT_SPI_DMA_TX_ADDR 0x3f7f1u
#define NT_BLD_CRC_EN_ADDR 0x3f30eu
#define NT_BLD_CRC_FLAG_ADDR 0x3f133u
#define NT_ILM_DES_ADDR 0x3f128u
#define NT_ILM_LEN_ADDR 0x3f118u
#define NT_ILM_CRC_ADDR 0x3f100u
#define NT_DLM_DES_ADDR 0x3f12cu
#define NT_DLM_LEN_ADDR 0x3f130u
#define NT_DLM_CRC_ADDR 0x3f104u
#define NT_ILM_CRC_RESULT_ADDR 0x3f120u
#define NT_DLM_CRC_RESULT_ADDR 0x3f124u
#define NT_TX_COPY_STATUS_ADDR 0x3f7e8u

#define NT_EVENT_BUF_ADDR 0x2fe00u
#define NT_EVENT_RESET_COMPLETE 0x60u
#define NT_EVENT_HOST_CMD 0x50u
#define NT_EVENT_FWINFO 0x78u
#define NT_EVENT_PROJECTID 0x9au
#define NT_CMD_FW_CRC_ENABLE 0xaeu
#define NT_CMD_DEEP_SLEEP 0x11u
#define NT_RESET_STATE_INIT 0xa0u
#define NT_RESET_STATE_MAX 0xafu

#define NT_FLASH_SECTOR 4096u
#define NT_FW_HEADER_MIN 0x30u
#define NT_FW_MAX_PARTITIONS 64u
#define NT_POLL_MS 16u
#define NT_FRAME_READ (GTA4L_NOVATEK_FRAME_BYTES + 1u)

static const uint8_t kChipId[NT_CHIP_ID_LEN] =
    { 0xff, 0xff, 0xff, 0x23, 0x65, 0x03 };
static const uint8_t kChipIdMask[NT_CHIP_ID_LEN] =
    { 0, 0, 0, 1, 1, 1 };

struct nt_bin {
	uint32_t sram;
	uint32_t bin;
	uint32_t size;
	uint32_t crc;
};

struct nt_state {
	uint32_t stage;
	int32_t error;
	uint32_t id[NT_CHIP_ID_LEN];
	uint32_t id_match;
	uint32_t panel_index;
	uint32_t parts;
	uint32_t downloaded;
	uint32_t booted;
	uint32_t fw_ver;
	uint32_t frame_ok;
	uint32_t contacts;
	uint32_t max_x;
	uint32_t max_y;
	uint32_t reset_state[5];
	uint32_t wait_ms;
	uint32_t crc_flag;
	uint32_t ilm_actual;
	uint32_t dlm_actual;
	uint32_t fw_ok;
	uint32_t frame_tries;
	uint32_t frame_first[8];
	uint32_t frame_ck;
	uint32_t frame[NT_FRAME_READ];
	uint32_t count0;
	uint32_t count1;
	uint32_t irq_edges;
	uint32_t rs_end;
	uint32_t fi_end;
	uint32_t wb_ilm_expected;
	uint32_t wb_ilm_actual;
	uint32_t wb_dlm_expected;
	uint32_t wb_dlm_actual;
	uint32_t tx_dma;
	uint32_t tx_copy;
	struct nt_bin bin[NT_FW_MAX_PARTITIONS];
	uint32_t cascade;
};

#define NT_PANEL_ENTRY(name, blob, size) { name, blob, size },
struct nt_panel {
	const char *token;
	const unsigned char *blob;
	unsigned int size;
};
static const struct nt_panel nt_panels[] = {
	GTA4L_NOVATEK_PANELS(NT_PANEL_ENTRY)
	{ NULL, NULL, 0u }	/* keeps the table non-empty without embeddings */
};
#undef NT_PANEL_ENTRY
#define NT_PANEL_COUNT (sizeof(nt_panels) / sizeof(nt_panels[0]))
static struct nt_panel nt_active;
static char nt_active_token[32];

static struct nt_state nt;
static vm_offset_t nt_gcc_vote;
static vm_offset_t nt_gcc_branch;
static vm_offset_t nt_tlmm;
static vm_offset_t nt_wrap;
static vm_offset_t nt_se0;
static struct geni_spi nt_spi;

/* The HID ring is defined by the Himax glue (weak) and overridden by
 * ShengHidInput. The sink notification is exported by the same glue. */
extern volatile uint32_t native_touch_seq;
extern volatile uint32_t native_touch_count;
extern volatile int native_touch_ids[12];
extern volatile int native_touch_xs[12];
extern volatile int native_touch_ys[12];
extern void gta4l_touch_notify(void);
extern volatile uint32_t native_touch_hid_reports;
extern const char *gta4l_hid_row(char *out, size_t size);
/* Starts NativeHidInput; its start installs the sink that touch_notify
 * calls. Himax runs it at the end of its path, which the Novatek token
 * bypasses, so this path must start it itself. */
extern void gta4l_hid_start(void);
extern void gta4l_emmc_userdata_bounds(uint64_t *first_lba,
    uint64_t *blocks, uint32_t *valid);

static uint32_t
nt_read32(vm_offset_t base, uint32_t offset)
{
	return *(volatile uint32_t *)(base + offset);
}

static void
nt_write32(vm_offset_t base, uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)(base + offset) = value;
}

static uint32_t
nt_geni_read(void *ctx, uint32_t offset)
{
	(void)ctx;
	return nt_read32(nt_se0, offset);
}

static void
nt_geni_write(void *ctx, uint32_t offset, uint32_t value)
{
	(void)ctx;
	nt_write32(nt_se0, offset, value);
}

static uint32_t
nt_wrap_read(void *ctx, uint32_t offset)
{
	(void)ctx;
	return nt_read32(nt_wrap, offset);
}

static uint32_t
nt_branch_off(uint32_t value, uint32_t hwcg_aware)
{
	if ((hwcg_aware != 0u) && ((value & NT_GCC_CBCR_HWCG) != 0u)) {
		return 0u;
	}
	if ((value & NT_GCC_CBCR_CLK_OFF) == 0u) {
		return 0u;
	}
	if ((value & NT_GCC_CBCR_NOC_FSM_MASK) == NT_GCC_CBCR_FSM_ON) {
		return 0u;
	}
	return 1u;
}

static int
nt_vote_clocks(void)
{
	uint32_t expected;
	uint32_t halt;
	uint32_t retry;

	expected = nt_read32(nt_gcc_vote, NT_GCC_VOTE_OFF) |
	    NT_GCC_VOTE_M_AHB | NT_GCC_VOTE_S_AHB | NT_GCC_VOTE_CORE |
	    NT_GCC_VOTE_CORE_2X | NT_GCC_VOTE_SE0;
	nt_write32(nt_gcc_vote, NT_GCC_VOTE_OFF, expected);
	nt_write32(nt_gcc_vote, NT_GCC_GPLL0_OFF,
	    nt_read32(nt_gcc_vote, NT_GCC_GPLL0_OFF) | 1u);
	for (retry = 0u; retry < 100u; retry++) {
		halt = 0u;
		if (nt_branch_off(nt_read32(nt_gcc_branch,
		    NT_GCC_HALT_CORE_2X), 0u) != 0u) {
			halt |= 1u;
		}
		if (nt_branch_off(nt_read32(nt_gcc_branch,
		    NT_GCC_HALT_CORE), 0u) != 0u) {
			halt |= 2u;
		}
		if (nt_branch_off(nt_read32(nt_gcc_branch,
		    NT_GCC_HALT_M_AHB), 1u) != 0u) {
			halt |= 4u;
		}
		if (nt_branch_off(nt_read32(nt_gcc_branch,
		    NT_GCC_HALT_S_AHB), 1u) != 0u) {
			halt |= 8u;
		}
		if (nt_branch_off(nt_read32(nt_gcc_branch,
		    NT_GCC_HALT_SE0), 0u) != 0u) {
			halt |= 16u;
		}
		if (halt == 0u) {
			return 0;
		}
		IODelay(100u);
	}
	nt.error = -10 - (int32_t)halt;
	return -1;
}

static void
nt_pins_init(void)
{
	unsigned int pin;

	for (pin = 0u; pin < 4u; pin++) {
		nt_write32(nt_tlmm, NT_TLMM_CTL(pin),
		    NT_TLMM_CTL_MUX_QUP0 | NT_TLMM_CTL_PULL_UP);
	}
	/* GPIO 80 is the controller's IRQ line: input, pull-up, and latch
	 * falling edges without forwarding them to the GIC. */
	nt_write32(nt_tlmm, NT_TLMM_CTL(NT_IRQ_GPIO),
	    NT_TLMM_CTL_MUX_GPIO | NT_TLMM_CTL_PULL_UP);
	nt_write32(nt_tlmm, NT_TLMM_INTR_CFG(NT_IRQ_GPIO),
	    NT_TLMM_INTR_EDGE_FALLING);
	nt_write32(nt_tlmm, NT_TLMM_INTR_STATUS(NT_IRQ_GPIO), 0u);
	/* Leave GPIO 31 (panel reset) untouched. */
}

static int
nt_irq_take(void)
{
	uint32_t status = nt_read32(nt_tlmm,
	    NT_TLMM_INTR_STATUS(NT_IRQ_GPIO));

	if ((status & 1u) == 0u) {
		return 0;
	}
	nt_write32(nt_tlmm, NT_TLMM_INTR_STATUS(NT_IRQ_GPIO), 0u);
	return 1;
}

static int
nt_spi_init(void)
{
	int result;

	nt_spi.se.ctx = NULL;
	nt_spi.se.rd = nt_geni_read;
	nt_spi.se.wr = nt_geni_write;
	nt_spi.se.delay_us = IODelay;
	nt_spi.wrapper.ctx = NULL;
	nt_spi.wrapper.rd = nt_wrap_read;
	nt_spi.wrapper.wr = NULL;
	nt_spi.wrapper.delay_us = NULL;
	nt_spi.poll_limit = 100000u;
	nt_spi.poll_only = 1;
	result = geni_spi_read_info(&nt_spi);
	if (result != 0) {
		return result;
	}
	result = geni_spi_init(&nt_spi);
	if (result != 0) {
		nt_spi.allow_fifo_disabled = 1;
		result = geni_spi_init(&nt_spi);
		if (result != 0) {
			return result;
		}
	}
	result = geni_spi_setup(&nt_spi, NT_SPI_MODE, 0);
	if (result != 0) {
		return result;
	}
	return geni_spi_set_clock(&nt_spi, NT_SPI_HZ, NT_SCLK_HZ, 0);
}

static uint8_t nt_tx_frame[1u + NT_PAGE_CHUNK];

static int
nt_spi_write(uint8_t command, const uint8_t *data, uint32_t len)
{
	uint8_t *frame = nt_tx_frame;

	if (len > NT_PAGE_CHUNK) {
		return -1;
	}
	frame[0] = (uint8_t)(command | NT_SPI_WRITE_MASK);
	if (len != 0u) {
		memcpy(&frame[1], data, len);
	}
	return geni_spi_transfer(&nt_spi, frame, NULL, 1u + len, 0) == 0 ?
	    0 : -1;
}

static int
nt_spi_read(uint8_t command, uint8_t *data, uint32_t len)
{
	uint8_t frame[1u + NT_SPI_DUMMY_BYTES + NT_FRAME_READ];
	uint8_t reply[1u + NT_SPI_DUMMY_BYTES + NT_FRAME_READ];
	uint32_t at;

	if (len > NT_FRAME_READ) {
		return -1;
	}
	memset(frame, 0, sizeof(frame));
	frame[0] = (uint8_t)(command & NT_SPI_READ_MASK);
	if (geni_spi_transfer(&nt_spi, frame, reply,
	    1u + NT_SPI_DUMMY_BYTES + len, 0) != 0) {
		return -1;
	}
	for (at = 0u; at < len; at++) {
		data[at] = reply[1u + NT_SPI_DUMMY_BYTES + at];
	}
	return 0;
}

static int
nt_set_page(uint32_t addr)
{
	uint8_t page[2];

	page[0] = (uint8_t)((addr >> 15) & 0xffu);
	page[1] = (uint8_t)((addr >> 7) & 0xffu);
	return nt_spi_write(NT_REG_PAGE, page, 2u);
}

static int
nt_read_addr(uint32_t addr, uint8_t *data, uint32_t len)
{
	if (nt_set_page(addr) != 0) {
		return -1;
	}
	return nt_spi_read((uint8_t)(addr & 0x7fu), data, len);
}

static int
nt_write_addr(uint32_t addr, const uint8_t *data, uint32_t len)
{
	if (nt_set_page(addr) != 0) {
		return -1;
	}
	return nt_spi_write((uint8_t)(addr & 0x7fu), data, len);
}

static int
nt_write_addr_u8(uint32_t addr, uint8_t value)
{
	return nt_write_addr(addr, &value, 1u);
}

static int
nt_read_addr_u8(uint32_t addr, uint8_t *value)
{
	return nt_read_addr(addr, value, 1u);
}

static int
nt_eng_reset(void)
{
	if (nt_write_addr_u8(NT_ENG_RST_ADDR, 0x5au) != 0) {
		return -1;
	}
	IOSleep(2u);
	return 0;
}

static int
nt_bootloader_reset(void)
{
	if (nt_write_addr_u8(NT_SWRST_N8_ADDR, 0x69u) != 0) {
		return -1;
	}
	IOSleep(6u);
	return nt_write_addr_u8(NT_SPI_RD_FAST_ADDR, 0x00u);
}

static int
nt_identify(void)
{
	uint8_t id[NT_CHIP_ID_LEN];
	uint32_t i;
	uint32_t matched = 1u;

	nt.error = -20;
	if (nt_bootloader_reset() != 0) {
		return -1;
	}
	nt.error = -21;
	if (nt_read_addr(NT_CHIP_ID_ADDR, id, NT_CHIP_ID_LEN) != 0) {
		return -1;
	}
	for (i = 0u; i < NT_CHIP_ID_LEN; i++) {
		nt.id[i] = id[i];
		if ((kChipIdMask[i] != 0u) && (id[i] != kChipId[i])) {
			matched = 0u;
		}
	}
	nt.id_match = matched;
	nt.error = matched ? 0 : -22;
	return matched ? 0 : -1;
}

static uint32_t
nt_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* The image ends at the last whole sector carrying the vendor flag; its
 * first two bytes of that sector are the version and its complement. */
static uint32_t
nt_image_bytes(const uint8_t *data, uint32_t size)
{
	uint32_t sectors = size / NT_FLASH_SECTOR;

	while (sectors > 0u) {
		const uint8_t *flag = data + sectors * NT_FLASH_SECTOR - 3u;

		if (((flag[0] == 'N') && (flag[1] == 'V') && (flag[2] == 'T')) ||
		    ((flag[0] == 'M') && (flag[1] == 'O') && (flag[2] == 'D'))) {
			return sectors * NT_FLASH_SECTOR;
		}
		sectors--;
	}
	return 0u;
}

/* Partition table of a firmware package: ILM and DLM first, then the header
 * and information sections, then DLM overlays. The layout is the one the
 * tested Linux driver parses for this panel family. */
static int
nt_parse_blob(const uint8_t *data, uint32_t size)
{
	uint32_t need;
	uint32_t base;
	uint32_t end;
	uint32_t info = 0u;
	uint32_t ovly;
	uint32_t parts;
	uint32_t pos;
	uint32_t index;
	uint32_t found_header = 0u;

	need = nt_image_bytes(data, size);
	if (need == 0u) {
		return -1;
	}
	base = need - NT_FLASH_SECTOR;
	if ((uint8_t)(data[base] + data[base + 1u]) != 0xffu) {
		return -1;
	}
	end = nt_le32(data);
	if ((end < NT_FW_HEADER_MIN) || (end > need)) {
		return -1;
	}
	nt.cascade = (data[0x20u] & 0x02u) ? 1u : 0u;
	if (nt.cascade != 0u) {
		for (pos = 0x30u; pos < end / 2u; pos += 0x10u) {
			info++;
		}
		info++;
	} else {
		for (pos = 0x30u; pos < end; pos += 0x10u) {
			info++;
		}
	}
	ovly = (data[0x28u] & 0x10u) ? (data[0x28u] & 0x0fu) : 0u;
	parts = 2u + info + ovly;
	if (parts > NT_FW_MAX_PARTITIONS) {
		return -1;
	}
	bzero(nt.bin, sizeof(nt.bin));
	for (index = 0u; index < 2u; index++) {
		nt.bin[index].bin = nt_le32(data + index * 12u);
		nt.bin[index].sram = nt_le32(data + 4u + index * 12u);
		nt.bin[index].size = nt_le32(data + 8u + index * 12u);
		nt.bin[index].crc = nt_le32(data + 0x18u + index * 4u);
	}
	pos = 0u;
	for (index = 2u; index < 2u + info; index++) {
		if (found_header == 0u) {
			pos = 0x30u + 0x10u * (index - 2u);
		} else if (nt.cascade != 0u) {
			pos = end - 0x10u;
		}
		nt.bin[index].sram = nt_le32(data + pos);
		nt.bin[index].size = nt_le32(data + pos + 4u);
		nt.bin[index].bin = nt_le32(data + pos + 8u);
		nt.bin[index].crc = nt_le32(data + pos + 12u);
		if ((nt.bin[index].bin < end) && (nt.bin[index].size != 0u)) {
			found_header = 1u;
		}
	}
	for (index = 2u + info; index < parts; index++) {
		uint32_t n = index - 2u - info;
		uint32_t at = nt.bin[1].bin + 0x10u * n;

		if (at + 16u > need) {
			return -1;
		}
		nt.bin[index].sram = nt_le32(data + at);
		nt.bin[index].size = nt_le32(data + at + 4u);
		nt.bin[index].bin = nt_le32(data + at + 8u);
		nt.bin[index].crc = nt_le32(data + at + 12u);
	}
	for (index = 0u; index < parts; index++) {
		if ((nt.bin[index].bin > need) ||
		    (nt.bin[index].size > need - nt.bin[index].bin)) {
			return -1;
		}
	}
	nt.parts = parts;
	return 0;
}

static int
nt_write_sram(const struct nt_bin *part, const uint8_t *data)
{
	uint32_t offset = 0u;

	/* The vendor writes one byte past each partition and that byte comes
	 * from the image, so the bootloader CRC over size+1 matches. */
	while (offset <= part->size) {
		static uint8_t chunk[NT_PAGE_CHUNK + 1u];
		uint32_t left = part->size + 1u - offset;
		uint32_t take = (left > NT_PAGE_CHUNK) ? NT_PAGE_CHUNK : left;
		uint32_t copy = left;

		if (copy > take) {
			copy = take;
		}
		memset(chunk, 0, sizeof(chunk));
		memcpy(chunk, data + part->bin + offset, copy);
		if (nt_write_addr(part->sram + offset, chunk, take) != 0) {
			return -1;
		}
		offset += take;
	}
	return 0;
}

static int
nt_set_crc_bank(uint32_t des, uint32_t len_reg, uint32_t sum_reg,
    const struct nt_bin *part)
{
	uint8_t buf[4];

	buf[0] = (uint8_t)part->sram;
	buf[1] = (uint8_t)(part->sram >> 8);
	buf[2] = (uint8_t)(part->sram >> 16);
	if (nt_write_addr(des, buf, 3u) != 0) {
		return -1;
	}
	buf[0] = (uint8_t)part->size;
	buf[1] = (uint8_t)(part->size >> 8);
	buf[2] = (uint8_t)(part->size >> 16);
	if (nt_write_addr(len_reg, buf, 3u) != 0) {
		return -1;
	}
	buf[0] = (uint8_t)part->crc;
	buf[1] = (uint8_t)(part->crc >> 8);
	buf[2] = (uint8_t)(part->crc >> 16);
	buf[3] = (uint8_t)(part->crc >> 24);
	return nt_write_addr(sum_reg, buf, 4u);
}

static int
nt_wait_state(uint8_t state, uint32_t retries)
{
	uint8_t buf[5];
	uint32_t at;

	for (at = 0u; at <= retries; at++) {
		if (nt_read_addr(NT_EVENT_BUF_ADDR | NT_EVENT_RESET_COMPLETE,
		    buf, sizeof(buf)) == 0) {
			if ((buf[0] >= state) && (buf[0] <= NT_RESET_STATE_MAX)) {
				return 0;
			}
		}
		IOSleep(10u);
	}
	return -1;
}

static int
nt_wait_dma_tx(void)
{
	uint32_t at;
	uint8_t value;

	for (at = 0u; at < 200u; at++) {
		if (nt_read_addr_u8(NT_SPI_DMA_TX_ADDR, &value) != 0) {
			return -1;
		}
		if (value == 0u) {
			return 0;
		}
		IOSleep(1u);
	}
	return -1;
}

static int
nt_boot(const uint8_t *data)
{
	uint32_t index;
	uint32_t at;
	uint8_t value;

	nt.error = -30;
	if (nt_bootloader_reset() != 0) {
		return -1;
	}
	nt.error = -31;
	if ((nt_set_crc_bank(NT_ILM_DES_ADDR, NT_ILM_LEN_ADDR,
	    NT_ILM_CRC_ADDR, &nt.bin[0]) != 0) ||
	    (nt_set_crc_bank(NT_DLM_DES_ADDR, NT_DLM_LEN_ADDR,
	    NT_DLM_CRC_ADDR, &nt.bin[1]) != 0)) {
		return -1;
	}
	if (nt.cascade != 0u) {
		if (nt_write_addr_u8(NT_TX_AUTO_COPY_ADDR, 0x69u) != 0) {
			return -1;
		}
	}
	nt.error = -32;
	for (index = 0u; index < nt.parts; index++) {
		if (nt.bin[index].size == 0u) {
			continue;
		}
		if (nt_write_sram(&nt.bin[index], data) != 0) {
			return -1;
		}
	}
	if (nt.cascade != 0u) {
		if (nt_wait_dma_tx() != 0) {
			return -1;
		}
	}
	nt.error = -33;
	if (nt_read_addr_u8(NT_BLD_CRC_EN_ADDR, &value) != 0) {
		return -1;
	}
	value |= 0x80u;
	if (nt_write_addr_u8(NT_BLD_CRC_EN_ADDR, value) != 0) {
		return -1;
	}
	if ((nt_write_addr_u8(NT_EVENT_BUF_ADDR | NT_EVENT_RESET_COMPLETE,
	    0x00u) != 0) ||
	    (nt_write_addr_u8(NT_EVENT_BUF_ADDR | NT_EVENT_HOST_CMD,
	    NT_CMD_FW_CRC_ENABLE) != 0) ||
	    (nt_write_addr_u8(NT_BOOT_RDY_ADDR, 0x01u) != 0)) {
		return -1;
	}
	IOSleep(6u);
	nt.error = -34;
	{
		uint8_t state[5];
		uint32_t tries;

		bzero(nt.reset_state, sizeof(nt.reset_state));
		nt.wait_ms = 0u;
		for (tries = 0u; tries < 50u; tries++) {
			if (nt_read_addr(NT_EVENT_BUF_ADDR |
			    NT_EVENT_RESET_COMPLETE, state,
			    sizeof(state)) == 0) {
				uint32_t at;

				for (at = 0u; at < sizeof(state); at++) {
					nt.reset_state[at] = state[at];
				}
				if ((state[0] >= NT_RESET_STATE_INIT) &&
				    (state[0] <= NT_RESET_STATE_MAX)) {
					break;
				}
			}
			IOSleep(10u);
			nt.wait_ms += 10u;
		}
	}
	{
		uint8_t value;
		uint8_t crc[4];

		if (nt_read_addr_u8(NT_BLD_CRC_FLAG_ADDR, &value) == 0) {
			nt.crc_flag = value;
		}
		/* R_*_CHECKSUM holds the controller's computed result. */
		if (nt_read_addr(NT_ILM_CRC_RESULT_ADDR, crc,
		    sizeof(crc)) == 0) {
			nt.ilm_actual = nt_le32(crc);
		}
		if (nt_read_addr(NT_DLM_CRC_RESULT_ADDR, crc,
		    sizeof(crc)) == 0) {
			nt.dlm_actual = nt_le32(crc);
		}
	}
	{
		uint8_t value;
		uint8_t fw[2];

		if (nt_read_addr_u8(NT_TX_COPY_STATUS_ADDR, &value) == 0) {
			nt.tx_copy = value;
		}
		if (nt_read_addr_u8(NT_SPI_DMA_TX_ADDR, &value) == 0) {
			nt.tx_dma = value;
		}
		if ((nt_read_addr(NT_EVENT_BUF_ADDR | NT_EVENT_FWINFO,
		    fw, sizeof(fw)) == 0) &&
		    ((uint8_t)(fw[0] + fw[1]) == 0xffu)) {
			nt.fw_ok = 1u;
			nt.fw_ver = fw[0];
		}
	}
	{
		uint8_t back;

		if ((nt.bin[0].size != 0u) &&
		    (nt_read_addr(nt.bin[0].sram, &back, 1u) == 0)) {
			nt.wb_ilm_expected = data[nt.bin[0].bin];
			nt.wb_ilm_actual = back;
		}
		if ((nt.bin[1].size != 0u) &&
		    (nt_read_addr(nt.bin[1].sram, &back, 1u) == 0)) {
			nt.wb_dlm_expected = data[nt.bin[1].bin];
			nt.wb_dlm_actual = back;
		}
	}
	if ((nt.reset_state[0] < NT_RESET_STATE_INIT) ||
	    (nt.reset_state[0] > NT_RESET_STATE_MAX)) {
		return -1;
	}
	/* Baseline calibration is not fatal; give it time if it reports. */
	(void)nt_wait_state(0xa1u, 50u);
	nt.error = -35;
	for (at = 0u; at < 4u; at++) {
		uint8_t info[38];

		if (nt_read_addr(NT_EVENT_BUF_ADDR | NT_EVENT_FWINFO, info,
		    sizeof(info)) != 0) {
			return -1;
		}
		if ((uint8_t)(info[0] + info[1]) == 0xffu) {
			nt.fw_ver = info[0];
			nt.max_x = ((uint32_t)info[4] << 8) | info[5];
			nt.max_y = ((uint32_t)info[6] << 8) | info[7];
			if ((nt.max_x == 0u) || (nt.max_y == 0u)) {
				nt.max_x = 1200u;
				nt.max_y = 2000u;
			}
			break;
		}
	}
	if ((nt.max_x == 0u) || (nt.max_y == 0u)) {
		nt.max_x = 1200u;
		nt.max_y = 2000u;
	}
	if (nt_set_page(NT_EVENT_BUF_ADDR) != 0) {
		return -1;
	}
	nt.booted = 1u;
	nt.error = 0;
	return 0;
}

static int
nt_read_frame(uint8_t *data)
{
	return nt_spi_read(0x00u, data, NT_FRAME_READ);
}

/* Count plausible contacts; no checksum filter. */
static uint32_t
nt_count_contacts(const uint8_t *data, uint32_t offset, uint32_t *first_x,
    uint32_t *first_y)
{
	uint32_t count = 0u;
	uint32_t at;

	for (at = 0u; at < GTA4L_NOVATEK_MAX_FINGERS; at++) {
		const uint8_t *p = data + offset +
		    at * GTA4L_NOVATEK_FINGER_BYTES;
		uint32_t id = p[0] >> 3;
		uint32_t status = p[0] & 0x07u;
		uint32_t x;
		uint32_t y;

		if ((id == 0u) || (id > GTA4L_NOVATEK_MAX_FINGERS)) {
			continue;
		}
		if ((status != 0x01u) && (status != 0x02u)) {
			continue;
		}
		x = ((uint32_t)p[1] << 4) | (p[3] >> 4);
		y = ((uint32_t)p[2] << 4) | (p[3] & 0x0fu);
		if ((x >= 1200u) || (y >= 2000u)) {
			continue;
		}
		if (count == 0u) {
			*first_x = x;
			*first_y = y;
		}
		count++;
	}
	return count;
}

static void
nt_publish(const struct gta4l_novatek_contact *contacts, uint32_t count)
{
	uint32_t seq;
	uint32_t index;
	uint32_t max_x = (nt.max_x > 1u) ? (nt.max_x - 1u) : 1u;
	uint32_t max_y = (nt.max_y > 1u) ? (nt.max_y - 1u) : 1u;

	if (count > 12u) {
		count = 12u;
	}
	seq = native_touch_seq;
	native_touch_seq = seq | 1u;
	__asm__ volatile("dmb ish" ::: "memory");
	for (index = 0u; index < count; index++) {
		native_touch_ids[index] = (int)contacts[index].id;
		native_touch_xs[index] =
		    (int)(((uint32_t)contacts[index].x * 30479u) / max_x);
		native_touch_ys[index] =
		    (int)(((uint32_t)contacts[index].y * 20319u) / max_y);
	}
	native_touch_count = count;
	__asm__ volatile("dmb ish" ::: "memory");
	native_touch_seq = (seq + 2u) & ~1u;
	gta4l_touch_notify();
}

static uint32_t
nt_hid_requested(void)
{
	uint32_t value = 0u;

	return (PE_parse_boot_argn("gta4l-touch-hid", &value,
	    sizeof(value)) != 0) && (value == 1u) ? 1u : 0u;
}

/* The container in userdata names the fitted panel and carries its blob
 * (Gta4lTouchFirmware.h). The boot argument is an override, and the embedded
 * table is the development fallback. */
static const struct nt_panel *
nt_panel_for_boot(void)
{
	char name[32];
	char file[GTA4L_TOUCH_FW_NAME_BYTES];
	const char *panel;
	const uint8_t *blob = NULL;
	uint32_t bytes = 0u;
	uint32_t index;
	int written;

	name[0] = '\0';
	if (!PE_parse_boot_argn(NT_PANEL_ARG, name, sizeof(name))) {
		(void)gta4l_emmc_touch_firmware_panel(name, sizeof(name));
	}
	/* The live token is the bootloader's full name, e.g. nt36523_hlt_auo;
	 * the vendor file drops the controller prefix. Another controller's
	 * token is not this driver's panel. */
	panel = name;
	if (strncmp(panel, "nt36523_", 8) == 0) {
		panel += 8;
	} else if ((strncmp(panel, "hx83102e_", 9) == 0) ||
	    (strncmp(panel, "ft8201ab_", 9) == 0)) {
		return NULL;
	}
	if (panel[0] != '\0') {
		written = snprintf(file, sizeof(file), "novatek_ts_fw_%s.bin",
		    panel);
		if ((written > 0) && ((unsigned)written < sizeof(file)) &&
		    (gta4l_emmc_touch_firmware(file, &blob, &bytes) != 0)) {
			snprintf(nt_active_token, sizeof(nt_active_token), "%s",
			    name);
			nt_active.token = nt_active_token;
			nt_active.blob = blob;
			nt_active.size = bytes;
			return &nt_active;
		}
		for (index = 0u; index < NT_PANEL_COUNT; index++) {
			if ((nt_panels[index].blob != NULL) &&
			    (strcmp(nt_panels[index].token, panel) == 0)) {
				return &nt_panels[index];
			}
		}
	}
	for (index = 0u; index < NT_PANEL_COUNT; index++) {
		if (nt_panels[index].blob != NULL) {
			return &nt_panels[index];
		}
	}
	return NULL;
}

/* Bring up the bus and the controller. Returns 0 once the firmware runs. */
static int
nt_bring_up(const struct nt_panel **panel_out)
{
	const struct nt_panel *panel;

	nt.stage = 1u;
	nt.error = 0;
	nt_gcc_vote = ml_io_map(NT_GCC_VOTE_PHYS, 0x1000u);
	nt_gcc_branch = ml_io_map(NT_GCC_BRANCH_PHYS, 0x1000u);
	nt_tlmm = ml_io_map(NT_TLMM_WEST_PHYS, 0x60000u);
	if (nt_vote_clocks() != 0) {
		return -1;
	}
	nt.stage = 2u;
	nt_wrap = ml_io_map(NT_QUP_WRAP_PHYS, 0x1000u);
	nt_se0 = ml_io_map(NT_QUP_SE0_PHYS, 0x4000u);
	if ((nt_wrap == 0u) || (nt_se0 == 0u)) {
		nt.error = -30;
		return -1;
	}
	nt_pins_init();
	nt.stage = 3u;
	if (nt_spi_init() != 0) {
		nt.error = -31;
		return -1;
	}
	nt.stage = 4u;
	if (nt_eng_reset() != 0) {
		nt.error = -32;
		return -1;
	}
	nt.stage = 5u;
	if (nt_identify() != 0) {
		return -1;
	}
	panel = nt_panel_for_boot();
	if (panel == NULL) {
		nt.error = -40;
		return -1;
	}
	*panel_out = panel;
	return 0;
}

int
gta4l_novatek_run(void)
{
	const struct nt_panel *panel = NULL;
	struct gta4l_novatek_contact contacts[GTA4L_NOVATEK_MAX_FINGERS];
	uint8_t frame[NT_FRAME_READ];
	uint32_t count;
	uint32_t ticks = 0u;

	if (nt_bring_up(&panel) != 0) {
		IOLog("GTA4L-NT: bring-up failed st=%u err=%d\n", nt.stage,
		    (int)nt.error);
		return -1;
	}
	nt.stage = 6u;
	if (nt_parse_blob(panel->blob, panel->size) != 0) {
		nt.error = -41;
		IOLog("GTA4L-NT: firmware image %s rejected\n", panel->token);
		return -1;
	}
	nt.stage = 7u;
	if (nt_boot(panel->blob) != 0) {
		IOLog("GTA4L-NT: boot failed st=%u err=%d parts=%u cascade=%u\n",
		    nt.stage, (int)nt.error, nt.parts, nt.cascade);
		return -1;
	}
	nt.stage = 8u;
	nt.downloaded = 1u;
	IOLog("GTA4L-NT: firmware %s booted fw=%u %ux%u parts=%u hid=%u\n",
	    panel->token, nt.fw_ver, nt.max_x, nt.max_y, nt.parts,
	    nt_hid_requested());
	if (nt_hid_requested() == 0u) {
		return 0;
	}
	gta4l_hid_start();
	for (;;) {
		if (nt_read_frame(frame) == 0) {
			/* The trailing byte is not a reliable checksum on this
			 * firmware (a hardware frame with a valid contact does
			 * not match the two's complement rule). The id, status
			 * and coordinate checks reject garbage instead. */
			count = gta4l_novatek_frame_decode(frame,
			    contacts, GTA4L_NOVATEK_MAX_FINGERS,
			    (uint16_t)nt.max_x, (uint16_t)nt.max_y);
			nt.frame_ok++;
			nt.contacts += count;
			nt_publish(contacts, count);
		}
		/* One line every 10 s so a dead touch is readable from the log
		 * window: frames read, contacts decoded, reports submitted. */
		if ((++ticks % 625u) == 0u) {
			char row[160];

			row[0] = '\0';
			(void)gta4l_hid_row(row, sizeof(row));
			IOLog("GTA4L-NT: frames=%u contacts=%u rep=%u%s\n",
			    nt.frame_ok, nt.contacts,
			    (unsigned)native_touch_hid_reports, row);
		}
		IOSleep(NT_POLL_MS);
	}
	return 0;
}

static unsigned int
nt_line_hex(char *out, unsigned int used, uint32_t value, uint32_t digits)
{
	static const char hex[] = "0123456789abcdef";
	uint32_t at;

	for (at = 0u; at < digits; at++) {
		out[used++] = hex[(value >> ((digits - 1u - at) * 4u)) & 0xfu];
	}
	return used;
}

static unsigned int
nt_line_dec(char *out, unsigned int used, uint64_t value)
{
	char digits[21];
	uint32_t at = 0u;

	do {
		digits[at++] = (char)('0' + (value % 10u));
		value /= 10u;
	} while ((value != 0u) && (at < sizeof(digits)));
	while (at > 0u) {
		out[used++] = digits[--at];
	}
	return used;
}

int
gta4l_novatek_probe_line(char *out, unsigned int size)
{
	static const char hex[] = "0123456789abcdef";
	uint32_t enabled = 0u;
	uint32_t frame = 0u;
	const struct nt_panel *panel = NULL;
	unsigned int used;
	unsigned int i;

	if ((PE_parse_boot_argn(NT_ARG, &enabled, sizeof(enabled)) == 0) ||
	    (enabled == 0u)) {
		return 0;
	}
	if (nt_bring_up(&panel) == 0) {
		nt.stage = 6u;
		if ((panel != NULL) && (nt_parse_blob(panel->blob,
		    panel->size) == 0)) {
			/* The diagnostic exists to boot the firmware and read
			 * one frame; there is no separate download token. */
			nt.stage = 7u;
			if (nt_boot(panel->blob) == 0) {
				uint8_t data[NT_FRAME_READ];
				uint32_t tries;

				nt.stage = 8u;
				nt.downloaded = 1u;
				/* A report exists only while a finger is down;
				 * wait up to 10 s so the owner can hold one. */
				for (tries = 0u; tries < 200u; tries++) {
					if (nt_read_frame(data) == 0) {
						uint32_t at;

						uint32_t fx = 0u;
						uint32_t fy = 0u;

						if (nt_irq_take() != 0) {
							nt.irq_edges++;
						}

						nt.frame_tries++;
						for (at = 0u;
						    at < NT_FRAME_READ; at++) {
							nt.frame[at] = data[at];
							if (at < 8u) {
								nt.frame_first[at] =
								    data[at];
							}
						}
						nt.frame_ck = 0u;
						nt.count0 = nt_count_contacts(
						    data, 0u, &fx, &fy);
						nt.count1 = nt_count_contacts(
						    data, 1u, &fx, &fy);
						frame = (nt.count0 != 0u) ||
						    (nt.count1 != 0u) ? 1u : 0u;
						if (frame != 0u) {
							break;
						}
					}
					IOSleep(100u);
				}
				nt.frame_ok = frame;
				{
					uint8_t state[5];
					uint8_t fw[2];

					if (nt_read_addr(NT_EVENT_BUF_ADDR |
					    NT_EVENT_RESET_COMPLETE, state,
					    sizeof(state)) == 0) {
						nt.rs_end = state[0];
					}
					if ((nt_read_addr(NT_EVENT_BUF_ADDR |
					    NT_EVENT_FWINFO, fw,
					    sizeof(fw)) == 0) &&
					    ((uint8_t)(fw[0] + fw[1]) == 0xffu)) {
						nt.fi_end = 1u;
					}
				}
			}
		} else {
			nt.error = -41;
		}
	}
	if ((out == NULL) || (size < 48u)) {
		return 1;
	}
	memcpy(out, "gta4l nt: st=", 13);
	used = 13u;
	out[used++] = (char)('0' + (nt.stage % 10u));
	out[used++] = '/';
	out[used++] = (nt.error < 0) ? '-' : '+';
	used = nt_line_dec(out, used, (nt.error < 0) ?
	    (uint64_t)(-nt.error) : (uint64_t)nt.error);
	memcpy(out + used, " id=", 4);
	used += 4u;
	for (i = 0u; i < NT_CHIP_ID_LEN; i++) {
		out[used++] = hex[(nt.id[i] >> 4) & 0xfu];
		out[used++] = hex[nt.id[i] & 0xfu];
	}
	memcpy(out + used, " match=", 7);
	used += 7u;
	out[used++] = (char)('0' + (nt.id_match & 1u));
	memcpy(out + used, " parts=", 7);
	used += 7u;
	out[used++] = hex[(nt.parts >> 4) & 0xfu];
	out[used++] = hex[nt.parts & 0xfu];
	memcpy(out + used, " fw=", 4);
	used += 4u;
	out[used++] = hex[(nt.fw_ver >> 4) & 0xfu];
	out[used++] = hex[nt.fw_ver & 0xfu];
	memcpy(out + used, " frame=", 7);
	used += 7u;
	out[used++] = (char)('0' + (frame & 1u));
	memcpy(out + used, " ft=", 4);
	used += 4u;
	used = nt_line_dec(out, used, nt.frame_tries);
	memcpy(out + used, " c0=", 4);
	used += 4u;
	used = nt_line_dec(out, used, nt.count0);
	memcpy(out + used, " c1=", 4);
	used += 4u;
	used = nt_line_dec(out, used, nt.count1);
	memcpy(out + used, " irq=", 5);
	used += 5u;
	used = nt_line_dec(out, used, nt.irq_edges);
	memcpy(out + used, " rs2=", 5);
	used += 5u;
	used = nt_line_hex(out, used, nt.rs_end, 2u);
	memcpy(out + used, " fi2=", 5);
	used += 5u;
	out[used++] = nt.fi_end ? '1' : '0';
	memcpy(out + used, " rs=", 4);
	used += 4u;
	for (i = 0u; i < 5u; i++) {
		used = nt_line_hex(out, used, nt.reset_state[i], 2u);
	}
	memcpy(out + used, " ms=", 4);
	used += 4u;
	used = nt_line_dec(out, used, nt.wait_ms);
	memcpy(out + used, " crc=", 5);
	used += 5u;
	used = nt_line_hex(out, used, nt.crc_flag, 2u);
	memcpy(out + used, " fi=", 4);
	used += 4u;
	out[used++] = nt.fw_ok ? '1' : '0';
	memcpy(out + used, " ilm=", 5);
	used += 5u;
	used = nt_line_hex(out, used, nt.bin[0].crc, 8u);
	out[used++] = '/';
	used = nt_line_hex(out, used, nt.ilm_actual, 8u);
	memcpy(out + used, " dlm=", 5);
	used += 5u;
	used = nt_line_hex(out, used, nt.bin[1].crc, 8u);
	out[used++] = '/';
	used = nt_line_hex(out, used, nt.dlm_actual, 8u);
	memcpy(out + used, " wb=", 4);
	used += 4u;
	used = nt_line_hex(out, used, nt.wb_ilm_expected, 2u);
	out[used++] = '/';
	used = nt_line_hex(out, used, nt.wb_ilm_actual, 2u);
	out[used++] = ' ';
	used = nt_line_hex(out, used, nt.wb_dlm_expected, 2u);
	out[used++] = '/';
	used = nt_line_hex(out, used, nt.wb_dlm_actual, 2u);
	memcpy(out + used, " tx=", 4);
	used += 4u;
	used = nt_line_hex(out, used, nt.tx_dma, 2u);
	out[used++] = '/';
	used = nt_line_hex(out, used, nt.tx_copy, 2u);
	{
		uint64_t first_lba = 0u;
		uint64_t blocks = 0u;
		uint32_t valid = 0u;

		gta4l_emmc_userdata_bounds(&first_lba, &blocks, &valid);
		memcpy(out + used, " gpt=", 5);
		used += 5u;
		used = nt_line_dec(out, used, first_lba);
		out[used++] = '+';
		used = nt_line_dec(out, used, blocks);
		memcpy(out + used, " v=", 3);
		used += 3u;
		out[used++] = (char)('0' + (valid & 1u));
	}
	out[used] = '\n';
	used++;
	memcpy(out + used, "frame=", 6);
	used += 6u;
	for (i = 0u; i < NT_FRAME_READ; i++) {
		used = nt_line_hex(out, used, nt.frame[i], 2u);
	}
	out[used] = 0;
	return 1;
}
