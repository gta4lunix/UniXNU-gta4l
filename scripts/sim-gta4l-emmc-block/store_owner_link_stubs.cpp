// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Host-only link stubs for the store-owner handshake scenario. It exercises
// the mode reported to RamBlock, the bounded owner wait and the refusal, and
// stops before any controller transfer, so these stubs never run.

#include "Gta4lEmmcBlockTestSupport.h"
#include "Gta4lEmmc.h"

extern "C" {
uint8_t native_ram_block_seed_sha256[32];
}

int
gta4l_emmc_write_sector(struct gta4l_emmc_host *host, uint32_t lba,
    const void *buffer)
{
	(void)host;
	(void)lba;
	(void)buffer;
	gta4l_test_write_sector_calls++;
	if (gta4l_test_write_sector_hook != nullptr) {
		gta4l_test_write_sector_hook();
	}
	return gta4l_test_write_sector_result;
}

int
gta4l_emmc_write_blocks(struct gta4l_emmc_host *host, uint32_t lba,
    uint32_t blocks, const void *buffer)
{
	(void)host;
	(void)lba;
	(void)blocks;
	(void)buffer;
	return GTA4L_EMMC_ERR_UNSUPPORTED;
}

int
gta4l_emmc_write_blocks_adma(struct gta4l_emmc_host *host, uint32_t lba,
    uint32_t blocks, uint32_t desc_address, uint32_t desc_bytes,
    struct gta4l_emmc_adma_result *result)
{
	int rc = gta4l_test_adma_write_result;

	(void)host;
	(void)lba;
	(void)desc_address;
	(void)desc_bytes;
	gta4l_test_adma_write_calls++;
	if (result != nullptr) {
		memset(result, 0, sizeof(*result));
	}
	if ((rc == 0) && (gta4l_test_adma_write_source != nullptr) &&
	    (blocks * GTA4L_EMMC_BLOCK_BYTES <=
	    sizeof(gta4l_test_adma_write_data))) {
		memcpy(gta4l_test_adma_write_data,
		    gta4l_test_adma_write_source,
		    blocks * GTA4L_EMMC_BLOCK_BYTES);
	}
	if (result != nullptr) {
		result->transport_result = rc;
		result->completed_blocks = (rc == 0) ? blocks : 0u;
	}
	return rc;
}
