/*
 * Host-side simulated controller and eMMC card for the gta4l SDHCI v5 core.
 *
 * The production core in package/Gta4lEmmc.c is compiled unmodified against
 * the callbacks below. The simulator models the register semantics the core
 * depends on and records the writes so the tests can reject a wrong clock,
 * power, pad or command sequence. It does not execute firmware or touch a
 * device.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "Gta4lEmmc.h"

/* Test seam compiled into the core only with GTA4L_EMMC_HOST_TEST. */
int gta4l_emmc_wait_busy_release_test(struct gta4l_emmc_host *host);

#define SIM_SDHCI_SIZE 0x1000u
#define SIM_GCC_WORDS  0x40u
#define SIM_TLMM_WORDS 0x04u
#define SIM_MAX_LOG    128u
#define SIM_MAX_RESPONSE_READS 64u
#define SIM_MB_TEST_BLOCKS 21u

/* Timeline boundary variants: the default is the production 19-point
 * schedule with the full 100000-iteration poll. The host test builds two
 * copies with a shortened command timeout and with a reduced store capacity,
 * passing the expected values here so the same scenario body can assert the
 * real saturation and short-budget behaviour. */
#ifndef SIM_TIMELINE_EXPECT_COUNT
#define SIM_TIMELINE_EXPECT_COUNT GTA4L_EMMC_CMD3_TIMELINE_SCHEDULES
#endif
#ifndef SIM_TIMELINE_EXPECT_OVERFLOW
#define SIM_TIMELINE_EXPECT_OVERFLOW 0u
#endif
#ifndef SIM_TIMELINE_EXPECT_TERMINAL
#define SIM_TIMELINE_EXPECT_TERMINAL GTA4L_EMMC_MAX_POLL_ITERATIONS
#endif
#ifndef SIM_TIMELINE_EXPECT_LAST
#define SIM_TIMELINE_EXPECT_LAST 99999u
#endif

/* Independent copies of the SDHCI semantics the simulator enforces. These
 * are deliberately not taken from the production header, so a mutated header
 * cannot change what the simulator accepts. */
#define SIM_CMD_DATA            0x0020u
#define SIM_CMD_CRC             0x0008u
#define SIM_CMD_INDEX           0x0010u
#define SIM_CMD_CRC_NONE        0xFFu
/* Bus-width switch and bus-test protocol values (JEDEC 6.6.94 and 7.5.4,
 * Linux mmc_select_bus_width()/mmc_send_bus_test()). Kept independent of the
 * production header so a mutated define cannot change what the card model
 * accepts. */
#define SIM_CMD6                6u
#define SIM_CMD14               14u
#define SIM_CMD19               19u
#define SIM_BUS_WIDTH_OFF       183u
#define SIM_HS_TIMING_OFF       185u
#define SIM_SWITCH_ACCESS       0x03000000u
#define SIM_SWITCH_CMD_SET      0x00000001u
#define SIM_HOST_CONTROL_4BIT   0x02u
#define SIM_HOST_CONTROL_8BIT   0x20u
#define SIM_BUS_TEST_4_BYTES    4u
#define SIM_BUS_TEST_8_BYTES    8u
#define SIM_TM_DMA_EN           0x0001u
#define SIM_TM_BLOCK_COUNT_EN   0x0002u
#define SIM_HOST_DMA_MASK       0x0018u
#define SIM_HOST_DMA_ADMA2      0x0010u
#define SIM_ADMA_DESC_VALID     0x0001u
#define SIM_ADMA_DESC_END       0x0002u
#define SIM_ADMA_DESC_ACT_TRAN  0x0020u
#define SIM_ADMA_ERR_TDAT       0x0003u
#define SIM_ADMA_ERR_LENGTH     0x0004u
#define SIM_DMA_REGIONS         4u
#define SIM_INT_BWR             0x0010u
#define SIM_TM_READ             0x0010u
#define SIM_TM_MULTI            0x0020u
#define SIM_TM_AUTO_CMD12       0x0004u
#define SIM_CTRL_VDD_180        0x0008u
#define SIM_PAD_PWR_SWITCH_EN   0x00008000u
#define SIM_PAD_PWR_SWITCH      0x00010000u
#define SIM_DLL_RST             0x40000000u
#define SIM_DLL_PDN             0x20000000u
#define SIM_VENDOR_MCLK_SEL_MASK   0x00000300u
#define SIM_VENDOR_MCLK_SEL_DFLT   0x00000200u
#define SIM_VENDOR_MCLK_SEL_HS400  0x00000300u
#define SIM_VENDOR_HC_SELECT_IN_EN 0x00040000u
#define SIM_VENDOR_HC_SELECT_IN_MASK 0x00380000u
#define SIM_VENDOR_CLK_PWRSAVE     0x00000002u
#define SIM_VENDOR_SPEC_POR        0x00000A9Cu
#define SIM_VENDOR3_PWRSAVE_DLL    0x00000008u
#define SIM_VENDOR_INITIAL         0x00318A0Cu
#define SIM_POWER_SETTLE_US     10000u
#define SIM_CARD_CLOCK_SETTLE_US 1000u
#define SIM_CMD0_DELAY_US       1000u
#define SIM_CMD0_POST_DELAY_US  2000u

/* Independent GCC SDCC1 offsets and reset/branch/RCG semantics. */
#define SIM_GCC_BCR             0x00u
#define SIM_GCC_APPS_CBCR       0x04u
#define SIM_GCC_AHB_CBCR        0x08u
#define SIM_GCC_ICE_CBCR        0x0Cu
#define SIM_GCC_APPS_CMD        0x28u
#define SIM_GCC_APPS_CFG        0x2Cu
#define SIM_GCC_APPS_M          0x30u
#define SIM_GCC_APPS_N          0x34u
#define SIM_GCC_APPS_D          0x38u
#define SIM_BCR_BLOCK_RESET     0x00000001u
#define SIM_BCR_DELAY_US        200u
#define SIM_CBCR_CLOCK_ENABLE   0x00000001u
#define SIM_CBCR_CLK_OFF        0x80000000u
#define SIM_RCG_CMD_UPDATE      0x00000001u

struct sim {
	uint8_t  sdhci[SIM_SDHCI_SIZE];
	uint32_t gcc[SIM_GCC_WORDS];
	uint32_t tlmm[SIM_TLMM_WORDS];
	uint16_t normal_int;
	uint16_t error_int;
	uint16_t normal_enable;
	uint16_t error_enable;
	uint16_t normal_signal;
	uint16_t error_signal;
	uint16_t block_size;
	uint16_t block_count;
	uint16_t transfer_mode;
	uint32_t pwr_status;
	uint32_t power_ack;
	uint32_t pwr_poll_count;
	uint32_t io_poll_count;
	uint32_t last_clear;
	uint32_t churn_count;
	uint32_t buffer_data[GTA4L_EMMC_BLOCK_BYTES / 4u];
	uint32_t buffer_index;
	uint32_t last_cmd;
	uint32_t last_cmd_argument;
	uint32_t cmd_count;
	uint32_t cmd3_argument;
	uint32_t rca;
	uint32_t sector_count;
	uint32_t partition_config;
	uint8_t  ext_csd[GTA4L_EMMC_EXT_CSD_BYTES];
	uint32_t cid[4];
	uint32_t csd[4];
	uint64_t time_us;
	uint64_t card_clock_time_us;
	uint64_t power_ack_time_us;
	uint64_t cmd0_time_us;
	uint64_t cmd1_time_us;
	uint64_t cmd1_ready_time_us;
	uint64_t cmd1_attempt_time_us[4];
	uint64_t cmd2_time_us;
	uint32_t cmd1_attempt_count;
	int cmd1_seen;
	uint32_t log_event[SIM_MAX_LOG];
	uint32_t log_a[SIM_MAX_LOG];
	uint32_t log_b[SIM_MAX_LOG];
	uint32_t log_count;

	int reset_timeout;
	int clock_timeout;
	int power_off;
	int rcg_busy;
	int cmd_timeout;
	int cmd6_no_cc;
	int cmd_inhibit;
	uint32_t cmd_crc_index;
	int cmd_crc_with_cc;
	int clear_response_on_w1c;
	int clear_response_on_normal_w1c;
	int preserve_host_control2;
	int cmd_index;
	int data_timeout;
	int data_crc;
	int no_tc;
	int no_brr;
	int card_never_ready;
	int bad_cid;
	int bad_csd;
	int cmd3_error;
	int power_no_request;
	int power_stuck;
	int power_io_only;
	int power_delayed_bus;
	int power_io_delayed;
	int power_wrong_io;
	int power_io_wrong_then_correct;
	int power_late_bus_only;
	int power_io_then_wrong;
	int power_opposite_io;
	int power_io_on_ack;
	int ack_io_injected;
	int power_churn;
	int bus_acked;
	int bus_delayed_emitted;
	int io_delayed_emitted;
	int data_sector_4k;
	int data_sector_size_code;
	int data_late_error_words;
	int data_late_error_emitted;
	/* Single-sector CMD24 PIO model: the host fills one block through the
	 * buffer port; the card stores it and completes with TC. */
	int write_active;
	int write_no_tc;
	int write_data_crc;
	int write_data_timeout;
	int write_response_error;
	int write_fifo_stall;
	uint32_t write_fifo_stall_after;
	uint32_t write_lba;
	uint32_t write_words;
	uint8_t write_sector[GTA4L_EMMC_BLOCK_BYTES];
	/* CMD23 + CMD25 multi-block write model. SET_BLOCK_COUNT is remembered
	 * and CMD25 fills that many blocks through the buffer port. */
	int cmd23_error;
	uint32_t cmd23_count;
	uint32_t cmd25_count;
	uint32_t write_multi_blocks;
	uint32_t write_multi_words;
	uint8_t write_multi[GTA4L_EMMC_MAX_MULTI_BLOCKS *
	    GTA4L_EMMC_BLOCK_BYTES];
	/* Multi-block CMD18/CMD12 model. The data phase runs until the
	 * configured block count has been drained, then the stop is required
	 * to release the modeled DAT line. */
	int mb_active;
	int mb_dat_inhibit;
	int mb_done;
	int mb_no_cc;
	int mb_stop_no_tc;
	int mb_late_cc;
	int mb_stop_count;
	int auto_cmd12_seen;
	int mb_response_error;
	uint32_t mb_count;
	uint32_t mb_argument;
	uint32_t mb_issued_block_size;
	uint32_t mb_issued_block_count;
	uint32_t mb_stop_normal_reads;
	/* Delayed CMD18 events for the post-bound drain model. Delays are
	 * microseconds from the event's scheduling point (the issue for an
	 * error, the penultimate drain for the last BRR, the final drain for
	 * TC); -1 keeps the immediate model. mb_no_tc withholds completion so
	 * the drain window can be exhausted. */
	int mb_tc_delay_us;
	int mb_last_brr_delay_us;
	int mb_error_delay_us;
	int mb_error_status;
	int mb_no_tc;
	int mb_tc_pending;
	int mb_last_brr_pending;
	int mb_error_pending;
	uint64_t mb_tc_due_us;
	uint64_t mb_last_brr_due_us;
	uint64_t mb_error_due_us;
	/* Polled 32-bit ADMA2 model. The table and destination are registered
	 * physical regions; the transfer copies sector data into the
	 * descriptor addresses and sets TC (unless withheld or failed). */
	int adma_dma_enabled;
	int adma_no_tc;
	int adma_error_at;
	int adma_length_mismatch;
	int adma_corrupt_at;
	uint32_t adma_sys_addr;
	uint32_t adma_error_status;
	uint32_t adma_blocks_copied;
	/* gta4l-emmc-irq model. A nonzero TC or error delay withholds that
	 * event until the simulated clock reaches it, so the data loop has to
	 * wait. irq_mode picks the interrupt behaviour: working, lost (never
	 * fires) or refused (the caller may not sleep). The handler model
	 * masks both signal enables and moves the sequence, like the board
	 * handler; it never clears the status. */
	uint32_t adma_tc_delay_us;
	uint32_t adma_irq_error_delay_us;
	uint64_t adma_tc_due_us;
	uint64_t adma_irq_error_due_us;
	int irq_mode;
	uint32_t irq_sequence;
	uint32_t irq_begin_calls;
	uint32_t irq_wait_calls;
	uint32_t irq_fired;
	uint32_t irq_cc_rearmed;
	uint32_t irq_bad_arm;
	uint32_t irq_early;
	uint32_t cmd_late_error_index;
	int cmd_late_error_emitted;
	int power_written;
	int card_clock_before_power;
	int card_clock_enabled;
	int reset_written;
	int bcr_reset;
	int branch_writes;
	int apps_branch_fail;
	int ahb_branch_fail;
	int trace_armed;
	int bcr_asserted;
	int bcr_deasserted;
	int bcr_assert_pending;
	int bcr_reasserted;
	int bcr_short_pulse;
	int sdhci_before_bcr_deassert;
	int sdhci_before_clocks;
	int apps_branch_enabled;
	int ahb_branch_enabled;
	int dll_rst_written;
	int dll_pdn_written;
	int dll_pdn_before_rst;
	uint64_t bcr_assert_time_us;
	uint64_t bcr_pulse_us;
	uint32_t cmd1_timeouts_remaining;
	uint32_t cmd1_not_ready_remaining;
	/* Hypothetical timing model: after a ready CMD1 the controller's
	 * internal CRC source remains busy for cmd1_crc_retire_us; a CMD2
	 * inside that window latches CMD_CRC without loading a CID. This is
	 * an explicit experiment model, not hardware confirmation. The
	 * pre-CMD2 status clears do not reset the modeled timer. */
	int cmd1_crc_retire_us;
	int cmd1_crc_retire_pending;
	int cmd2_keep_response;
	int cmd2_ocr_like_response;
	int cmd2_normalized_layout;
	int cmd3_no_cc;
	int cmd3_late_cc;
	int cmd3_stale_cc;
	int cmd3_identify_status;
	int cmd3_timeouts_remaining;
	int cmd3_r1_error_after;
	uint32_t cmd3_count;
	uint32_t cmd3_arguments[4];
	int enable_readback_wrong;
	uint32_t cmd3_normal_reads;
	/* CMD7 R1b modeling. Delays are microseconds from command issue; -1
	 * means the event never occurs. Events are applied from modeled time,
	 * not from status-read counts. */
	int cmd7_cc_immediate;
	int cmd7_tc_immediate;
	int cmd7_cc_delay;
	int cmd7_tc_delay;
	int cmd7_error_delay;
	int cmd7_error_status;
	int cmd7_keep_response;
	int cmd7_fresh_response;
	int cmd7_toggle_status;
	int cmd7_script;
	const uint32_t *cmd7_script_values;
	uint32_t cmd7_script_length;
	uint32_t cmd7_script_index;
	int cmd7_tc_raised;
	uint32_t cmd7_normal_reads;
	uint32_t cmd7_error_reads;
	uint32_t cmd7_window[4];
	uint64_t cmd7_issue_time_us;
	uint64_t cmd7_cc_time_us;
	uint64_t cmd7_tc_time_us;
	uint64_t cmd7_error_time_us;
	int cmd7_cc_time_valid;
	int cmd7_tc_time_valid;
	int cmd7_error_time_valid;
	int cmd7_cc_due;
	int cmd7_tc_due;
	int cmd7_error_due;
	int cmd7_cc_applied;
	int cmd7_busy;
	int cmd7_cc_observed;
	int cmd7_tc_observed;
	int cmd7_error_observed;
	int cmd7_early_command;
	int cmd7_access_latency_us;
	int cmd7_stale_status;
	int cmd7_stale_injected;
	/* PRESENT_STATE DAT0 line model: the real controller reports DAT0 high
	 * when the card is idle and low while it drives busy. dat0_busy_reads
	 * is consumed by direct helper scenarios; dat0_never_release keeps a
	 * direct helper run busy forever; dat0_cmd7_busy_* forces DAT0 low
	 * after CMD7 until the modeled deadline so the in-send_command wait
	 * can be tested through init. */
	int dat0_busy_reads;
	int dat0_never_release;
	int dat0_cmd7_busy_valid;
	uint64_t dat0_cmd7_busy_until_us;
	uint64_t cmd7_release_time_us;
	uint64_t cmd7_next_issue_time_us;
	int cmd7_next_index;
	int cmd7_command_readback;
	int response_read_before_cc;
	int irrelevant_tc_valid;
	uint32_t irrelevant_tc_index;
	uint32_t cmd9_normal_clear_count;
	uint32_t cmd2_normal_clear_count;
	uint32_t error_clear_count;
	uint32_t cmd_clear_count;
	uint32_t cmd_issue_clear[64];
	uint64_t cmd_issue_time_us[64];
	uint32_t response_read_count;
	uint32_t response_read_cmd[SIM_MAX_RESPONSE_READS];
	uint32_t response_read_clear[SIM_MAX_RESPONSE_READS];
	uint32_t response_read_offset[SIM_MAX_RESPONSE_READS];
	/* Bus-width switch (CMD6) and CMD19/CMD14 bus-test model. The card
	 * state is ext_csd[183]; CMD6 updates it unless a fault is enabled.
	 * CMD19 captures the written pattern and CMD14 returns its complement
	 * so the core's comparison runs against modeled card data. */
	uint32_t cmd6_count;
	uint32_t cmd6_argument;
	uint32_t cmd19_count;
	uint32_t cmd14_count;
	uint32_t bus_test_size;
	uint32_t bus_test_written_words;
	uint32_t bus_test_pattern[GTA4L_EMMC_BUS_TEST_8_BYTES / 4u];
	int bus_test_active;
	int bus_test_pattern_error;
	int bus_width_switch_error;
	int recover_width_switch_error;
	int bus_width_stuck;
	int bus_width_verify_mismatch;
	int bus_width_rollback_fail;
	int bus_width_restore_no_cc;
	int bus_width_readback_zero;
	int bus_width_recover_mismatch;
	int bus_width_recover_mismatch_once;
	int bus_width_busy;
	int bus_width_busy_polls;
	int hs_timing_stuck;
	int recover_final_read_timeout;
	int recover_final_read_no_brr;
	int cmd13_never_ready;
	uint32_t cmd13_ready_after;
	int write_latch_inhibit;
	uint32_t reset_cmd_count;
	int cmd13_timeout_once;
	int cmd13_timeout_all;
	uint32_t cmd13_timeout_count;
	uint32_t cmd24_count;
	int bus_test_data_timeout;
	int bus_test_read_timeout;
	int bus_test_data_crc;
	int bus_test_read_crc;
	int bus_test_status_error;
	int bus_test_read_status;
	int bus_test_corrupt_word;
	uint32_t bus_test_corrupt_xor;
	/* Rung-1 data-circuit reset model. bus_test_write_timeout latches
	 * CC + BufferWriteReady but never TC (the observed wedge) and leaves
	 * DAT_INHIBIT set until a data reset clears it.
	 * bus_test_reset_stuck keeps the SOFTWARE_RESET data bit from
	 * self-clearing; bus_test_reset_no_inhibit_clear lets the bit clear
	 * while DAT_INHIBIT survives. */
	int bus_test_write_timeout;
	int bus_test_dat_inhibit;
	int bus_test_reset_stuck;
	int bus_test_reset_no_inhibit_clear;
	/* Live PIO readiness is separate from the latched BRR bit. A block is
	 * ready only while the FIFO holds it; BRR stays set until a W1C. */
	int buffer_ready;
	int premature_fifo_read;
	int access_violation;
	int command_error;
	/* S2.1 timing model: optional per-FIFO-word read cost so the host
	 * diagnostic sees a nonzero drain phase. It defaults to zero and is
	 * set only by multi-timing-s21. */
	int buffer_read_cost_us;
};

/* Host-test physical-memory registry for the ADMA2 model. The production
 * core sees only 32-bit physical addresses; scenarios register the table and
 * destination buffers before issuing the transfer. */
struct sim_dma_region {
	uint32_t physical;
	uint32_t length;
	uint8_t *memory;
};

static struct sim_dma_region sim_dma_regions[SIM_DMA_REGIONS];
static uint32_t sim_dma_region_count;

static void
sim_dma_register(uint32_t physical, void *memory, uint32_t length)
{
	if (sim_dma_region_count >= SIM_DMA_REGIONS) {
		return;
	}
	sim_dma_regions[sim_dma_region_count].physical = physical;
	sim_dma_regions[sim_dma_region_count].length = length;
	sim_dma_regions[sim_dma_region_count].memory = (uint8_t *)memory;
	sim_dma_region_count++;
}

static uint8_t *
sim_dma_lookup(uint32_t address, uint32_t length)
{
	uint32_t index;

	for (index = 0; index < sim_dma_region_count; index++) {
		uint32_t base = sim_dma_regions[index].physical;

		if ((address >= base) &&
		    ((uint64_t)address + length <=
		    (uint64_t)base + sim_dma_regions[index].length)) {
			return sim_dma_regions[index].memory +
			    (address - base);
		}
	}
	return 0;
}

static int
sim_sdhci_width_ok(uint32_t offset, uint32_t width)
{
	switch (offset) {
	case 0x28u: /* HOST_CONTROL */
	case 0x29u: /* POWER_CONTROL */
	case 0x2Eu: /* TIMEOUT_CONTROL */
	case 0x2Fu: /* SOFTWARE_RESET */
	case 0x54u: /* ADMA_ERROR_STATUS */
		return width == 1u;
	case 0x04u: /* BLOCK_SIZE */
	case 0x06u: /* BLOCK_COUNT */
	case 0x0Cu: /* TRANSFER_MODE */
	case 0x0Eu: /* COMMAND */
	case 0x2Cu: /* CLOCK_CONTROL */
	case 0x30u: /* NORMAL_INT_STATUS */
	case 0x32u: /* ERROR_INT_STATUS */
	case 0x34u: /* NORMAL_INT_ENABLE */
	case 0x36u: /* ERROR_INT_ENABLE */
	case 0x38u: /* NORMAL_INT_SIGNAL */
	case 0x3Au: /* ERROR_INT_SIGNAL */
	case 0x3Eu: /* HOST_CONTROL2 */
	case 0xFEu: /* HOST_VERSION */
		return width == 2u;
	case 0x08u: /* ARGUMENT */
	case 0x10u: /* RESPONSE */
	case 0x14u:
	case 0x18u:
	case 0x1Cu:
	case 0x20u: /* BUFFER_DATA_PORT */
	case 0x24u: /* PRESENT_STATE */
	case 0x58u: /* ADMA_SYS_ADDR */
	case 0x40u: /* CAPABILITIES */
	case 0x44u: /* CAPABILITIES_1 */
	case 0x200u: /* CORE_DLL_CONFIG */
	case 0x208u: /* CORE_DLL_STATUS */
	case 0x20Cu: /* CORE_VENDOR_SPEC */
	case 0x250u: /* CORE_VENDOR_SPEC3 */
	case 0x240u: /* CORE_PWRCTL_STATUS */
	case 0x244u: /* CORE_PWRCTL_MASK */
	case 0x248u: /* CORE_PWRCTL_CLEAR */
	case 0x24Cu: /* CORE_PWRCTL_CTL */
	case 0x318u: /* MCI_VERSION */
		return width == 4u;
	default:
		return 0;
	}
}

static int
sim_region_ok(uint32_t offset, uint32_t width, uint32_t size)
{
	return ((offset % width) == 0u) && ((offset + width) <= size);
}

static void
sim_note_sdhci_access(struct sim *sim)
{
	if (sim->trace_armed == 0) {
		return;
	}
	if (sim->bcr_deasserted == 0) {
		sim->sdhci_before_bcr_deassert = 1;
	}
	if ((sim->apps_branch_enabled == 0) ||
	    (sim->ahb_branch_enabled == 0)) {
		sim->sdhci_before_clocks = 1;
	}
}

static void
sim_apply_cmd7_events(struct sim *sim)
{
	if (sim->last_cmd != GTA4L_EMMC_CMD7) {
		return;
	}
	if ((sim->cmd7_cc_due == 0) && (sim->cmd7_cc_time_valid != 0) &&
	    (sim->time_us >= sim->cmd7_cc_time_us)) {
		sim->normal_int |= GTA4L_EMMC_INT_CC;
		sim->cmd7_cc_due = 1;
		sim->cmd7_cc_applied = 1;
	}
	if ((sim->cmd7_tc_due == 0) && (sim->cmd7_tc_time_valid != 0) &&
	    (sim->time_us >= sim->cmd7_tc_time_us)) {
		sim->normal_int |= GTA4L_EMMC_INT_TC;
		sim->cmd7_tc_due = 1;
		sim->cmd7_tc_raised = 1;
		sim->cmd7_release_time_us = sim->time_us;
		sim->cmd7_busy = 0;
	}
	if ((sim->cmd7_error_due == 0) && (sim->cmd7_error_time_valid != 0) &&
	    (sim->time_us >= sim->cmd7_error_time_us)) {
		sim->error_int |= (uint16_t)sim->cmd7_error_status;
		sim->cmd7_error_due = 1;
	}
}

static void sim_apply_mb_events(struct sim *sim);

static uint8_t
sim_read8(void *context, uint32_t space, uint32_t offset)
{
	struct sim *sim = (struct sim *)context;

	if (space == GTA4L_EMMC_SPACE_SDHCI) {
		sim_note_sdhci_access(sim);
		if (!sim_sdhci_width_ok(offset, 1u)) {
			sim->access_violation = 1;
			return 0;
		}
		return sim->sdhci[offset];
	}
	if (space == GTA4L_EMMC_SPACE_GCC) {
		if (!sim_region_ok(offset, 1u, SIM_GCC_WORDS * 4u)) {
			sim->access_violation = 1;
			return 0;
		}
		return (uint8_t)(sim->gcc[offset / 4u] >> ((offset & 3u) * 8u));
	}
	if (space == GTA4L_EMMC_SPACE_TLMM) {
		if (!sim_region_ok(offset, 1u, SIM_TLMM_WORDS * 4u)) {
			sim->access_violation = 1;
			return 0;
		}
		return (uint8_t)(sim->tlmm[offset / 4u] >> ((offset & 3u) * 8u));
	}
	return 0;
}

static uint16_t
sim_read16(void *context, uint32_t space, uint32_t offset)
{
	struct sim *sim = (struct sim *)context;

	if (space == GTA4L_EMMC_SPACE_SDHCI) {
		sim_note_sdhci_access(sim);
		if (!sim_sdhci_width_ok(offset, 2u)) {
			sim->access_violation = 1;
			return 0;
		}
		if (offset == GTA4L_EMMC_REG_NORMAL_INT_STATUS) {
			uint16_t value;

			sim_apply_mb_events(sim);
			if ((sim->cmd3_late_cc != 0) &&
			    (sim->last_cmd == GTA4L_EMMC_CMD3)) {
				sim->cmd3_normal_reads++;
				if (sim->cmd3_normal_reads >
				    (GTA4L_EMMC_CMD_TIMEOUT_US /
				    GTA4L_EMMC_POLL_STEP_US)) {
					sim->normal_int |= GTA4L_EMMC_INT_CC;
				}
			}
			if ((sim->mb_late_cc != 0) &&
			    (sim->last_cmd == GTA4L_EMMC_CMD12)) {
				sim->mb_stop_normal_reads++;
				if (sim->mb_stop_normal_reads >
				    (GTA4L_EMMC_CMD_TIMEOUT_US /
				    GTA4L_EMMC_POLL_STEP_US)) {
					sim->normal_int |= GTA4L_EMMC_INT_CC;
				}
			}
			if (sim->last_cmd == GTA4L_EMMC_CMD7) {
				sim->cmd7_normal_reads++;
				sim_apply_cmd7_events(sim);
				if (sim->cmd7_toggle_status != 0) {
					sim->normal_int ^=
					    GTA4L_EMMC_INT_BRR;
				}
				if ((sim->cmd7_script != 0) &&
				    (sim->cmd7_script_length != 0u)) {
					uint32_t sample;

					if (sim->cmd7_script_index <
					    sim->cmd7_script_length) {
						sample =
						    sim->cmd7_script_values[
						    sim->cmd7_script_index];
					} else {
						sample =
						    sim->cmd7_script_values[
						    sim->cmd7_script_length -
						    1u];
					}
					if ((sample & 1u) != 0) {
						sim->normal_int |=
						    GTA4L_EMMC_INT_BRR;
					} else {
						sim->normal_int &=
						    (uint16_t)
						    ~GTA4L_EMMC_INT_BRR;
					}
					sim->cmd7_script_index++;
				}
			}
			value = sim->normal_int & sim->normal_enable;
			if ((sim->last_cmd == GTA4L_EMMC_CMD7) &&
			    ((value & GTA4L_EMMC_INT_CC) != 0)) {
				sim->cmd7_cc_observed = 1;
			}
			if ((sim->last_cmd == GTA4L_EMMC_CMD7) &&
			    ((value & GTA4L_EMMC_INT_TC) != 0)) {
				sim->cmd7_tc_observed = 1;
			}
			return value;
		}
		if (offset == GTA4L_EMMC_REG_ERROR_INT_STATUS) {
			uint16_t value;

			sim_apply_mb_events(sim);
			if (sim->last_cmd == GTA4L_EMMC_CMD7) {
				sim->cmd7_error_reads++;
				sim_apply_cmd7_events(sim);
			}
			value = sim->error_int & sim->error_enable;
			if ((sim->last_cmd == GTA4L_EMMC_CMD7) &&
			    ((value & GTA4L_EMMC_INT_ERR_MASK) != 0)) {
				sim->cmd7_error_observed = 1;
			}
			return value;
		}
		if (offset == GTA4L_EMMC_REG_NORMAL_INT_ENABLE) {
			return sim->enable_readback_wrong ?
			    0u : sim->normal_enable;
		}
		if (offset == GTA4L_EMMC_REG_ERROR_INT_ENABLE) {
			return sim->enable_readback_wrong ?
			    0u : sim->error_enable;
		}
		if ((offset == GTA4L_EMMC_REG_COMMAND) &&
		    (sim->last_cmd == GTA4L_EMMC_CMD7)) {
			/* Terminal captures read the command readback before
			 * the raw response window; mark them so the
			 * before-CC check covers only in-loop snapshots. */
			sim->cmd7_command_readback = 1;
		}
		return (uint16_t)(sim->sdhci[offset] |
		    ((uint16_t)sim->sdhci[offset + 1u] << 8));
	}
	if (space == GTA4L_EMMC_SPACE_GCC) {
		if (!sim_region_ok(offset, 2u, SIM_GCC_WORDS * 4u)) {
			sim->access_violation = 1;
			return 0;
		}
		return (uint16_t)(sim->gcc[offset / 4u] >> ((offset & 3u) * 8u));
	}
	if (space == GTA4L_EMMC_SPACE_TLMM) {
		if (!sim_region_ok(offset, 2u, SIM_TLMM_WORDS * 4u)) {
			sim->access_violation = 1;
			return 0;
		}
		return (uint16_t)(sim->tlmm[offset / 4u] >> ((offset & 3u) * 8u));
	}
	return 0;
}

static void
sim_fill_block(struct sim *sim, uint32_t lba);

/* Delayed CMD18 events for the post-bound drain scenarios. A scheduled error
 * wins over pending data and completion events. */
static void
sim_apply_mb_events(struct sim *sim)
{
	if (sim->last_cmd != GTA4L_EMMC_CMD18) {
		return;
	}
	if ((sim->mb_error_pending != 0) &&
	    (sim->time_us >= sim->mb_error_due_us)) {
		sim->mb_error_pending = 0;
		sim->mb_tc_pending = 0;
		sim->mb_last_brr_pending = 0;
		sim->mb_active = 0;
		sim->normal_int &= (uint16_t)~GTA4L_EMMC_INT_BRR;
		sim->error_int |= (uint16_t)sim->mb_error_status;
		return;
	}
	if ((sim->mb_last_brr_pending != 0) &&
	    (sim->time_us >= sim->mb_last_brr_due_us)) {
		sim->mb_last_brr_pending = 0;
		sim_fill_block(sim, sim->mb_argument +
		    (uint32_t)sim->mb_done);
		sim->normal_int |= GTA4L_EMMC_INT_BRR;
	}
	if ((sim->mb_tc_pending != 0) &&
	    (sim->time_us >= sim->mb_tc_due_us)) {
		sim->mb_tc_pending = 0;
		sim->normal_int |= GTA4L_EMMC_INT_TC;
	}
}

static uint32_t
sim_read32(void *context, uint32_t space, uint32_t offset)
{
	struct sim *sim = (struct sim *)context;

	if (space == GTA4L_EMMC_SPACE_SDHCI) {
		sim_note_sdhci_access(sim);
		if (!sim_sdhci_width_ok(offset, 4u)) {
			sim->access_violation = 1;
			return 0;
		}
		sim_apply_cmd7_events(sim);
		if (offset == GTA4L_EMMC_REG_CORE_PWRCTL_STATUS) {
			if (((sim->power_delayed_bus != 0) ||
			    (sim->power_late_bus_only != 0)) &&
			    (sim->power_written != 0) &&
			    (sim->bus_delayed_emitted == 0)) {
				sim->pwr_poll_count++;
				if (sim->pwr_poll_count >= 5u) {
					sim->pwr_status |=
					    GTA4L_EMMC_PWRCTL_BUS_ON;
					if (sim->power_delayed_bus != 0) {
						sim->pwr_status |=
						    GTA4L_EMMC_PWRCTL_IO_LOW;
					}
					sim->bus_delayed_emitted = 1;
				}
			}
			if (((sim->power_io_delayed != 0) ||
			    (sim->power_io_wrong_then_correct != 0) ||
			    (sim->power_io_then_wrong != 0)) &&
			    (sim->bus_acked != 0) &&
			    (sim->io_delayed_emitted == 0)) {
				sim->io_poll_count++;
				if (sim->io_poll_count >=
				    ((sim->power_io_then_wrong != 0) ? 1u : 5u)) {
					sim->pwr_status |=
					    (sim->power_io_then_wrong != 0) ?
					    GTA4L_EMMC_PWRCTL_IO_HIGH :
					    GTA4L_EMMC_PWRCTL_IO_LOW;
					sim->io_delayed_emitted = 1;
				}
			}
			if ((sim->power_churn != 0) &&
			    (sim->bus_acked != 0) &&
			    ((sim->pwr_status &
			    (GTA4L_EMMC_PWRCTL_IO_LOW |
			    GTA4L_EMMC_PWRCTL_IO_HIGH)) == 0)) {
				/* Raise the opposite of the last cleared bit
				 * so the core's post-ack read-back stays
				 * clean and the loop can only end by
				 * exhaustion, not by a quiet window. */
				sim->pwr_status |= (sim->last_clear &
				    GTA4L_EMMC_PWRCTL_IO_LOW) ?
				    GTA4L_EMMC_PWRCTL_IO_HIGH :
				    GTA4L_EMMC_PWRCTL_IO_LOW;
				sim->churn_count++;
			}
			return sim->pwr_status;
		}
		if (offset == GTA4L_EMMC_REG_BUFFER_DATA_PORT) {
			uint32_t value;

			/* A FIFO read while no block is ready is a protocol
			 * violation; the modeled read still returns data so
			 * the check reports the violation instead of hanging. */
			if (sim->buffer_ready == 0) {
				sim->premature_fifo_read = 1;
			}
			value = sim->buffer_data[
			    sim->buffer_index % (GTA4L_EMMC_BLOCK_BYTES / 4u)];
			sim->time_us +=
			    (uint64_t)sim->buffer_read_cost_us;
			sim->buffer_index++;
			if ((sim->buffer_index %
			    (GTA4L_EMMC_BLOCK_BYTES / 4u)) == 0u) {
				sim->buffer_ready = 0;
			}
			if ((sim->data_late_error_words > 0) &&
			    (sim->data_late_error_emitted == 0) &&
			    (sim->buffer_index >=
			    (uint32_t)sim->data_late_error_words)) {
				/* Model a data error that only becomes visible
				 * after the FIFO drain has already started. */
				sim->error_int |=
				    GTA4L_EMMC_INT_ERR_DATA_CRC;
				sim->data_late_error_emitted = 1;
			}
			if ((sim->mb_active != 0) &&
			    ((sim->buffer_index %
			    (GTA4L_EMMC_BLOCK_BYTES / 4u)) == 0u)) {
				/* One full multi-block sector was drained.
				 * Stage the next sector or raise the data
				 * transfer completion after the last one. */
				sim->mb_done++;
				if (sim->mb_done < (int)sim->mb_count) {
					if ((sim->mb_done ==
					    ((int)sim->mb_count - 1)) &&
					    (sim->mb_last_brr_delay_us >= 0)) {
						/* Withhold the last sector
						 * until the drain window. */
						sim->normal_int &=
						    (uint16_t)
						    ~GTA4L_EMMC_INT_BRR;
						sim->mb_last_brr_pending = 1;
						sim->mb_last_brr_due_us =
						    sim->time_us +
						    (uint64_t)sim->
						    mb_last_brr_delay_us;
					} else {
						sim_fill_block(sim,
						    sim->mb_argument +
						    (uint32_t)sim->mb_done);
					}
				} else {
					sim->mb_active = 0;
					sim->normal_int &=
					    (uint16_t)~GTA4L_EMMC_INT_BRR;
					if (sim->mb_no_tc == 0) {
						if (sim->mb_tc_delay_us >= 0) {
							sim->mb_tc_pending = 1;
							sim->mb_tc_due_us =
							    sim->time_us +
							    (uint64_t)sim->
							    mb_tc_delay_us;
						} else {
							sim->normal_int |=
							    GTA4L_EMMC_INT_TC;
						}
					}
				}
			}
			return value;
		}
		if ((offset >= GTA4L_EMMC_REG_RESPONSE) &&
		    (offset < (GTA4L_EMMC_REG_RESPONSE + 16u))) {
			if ((sim->last_cmd == GTA4L_EMMC_CMD7) &&
			    (sim->cmd7_cc_observed == 0) &&
			    (sim->cmd7_command_readback == 0)) {
				sim->response_read_before_cc = 1;
			}
			if ((sim->last_cmd == GTA4L_EMMC_CMD7) &&
			    (sim->cmd7_access_latency_us > 0)) {
				/* Explicit per-access latency for the final
				 * sample race only. */
				sim->time_us +=
				    (uint64_t)sim->cmd7_access_latency_us;
				sim_apply_cmd7_events(sim);
			}
			if (sim->response_read_count <
			    SIM_MAX_RESPONSE_READS) {
				sim->response_read_cmd[
				    sim->response_read_count] =
				    sim->last_cmd;
				sim->response_read_clear[
				    sim->response_read_count] =
				    sim->error_clear_count;
				sim->response_read_offset[
				    sim->response_read_count] = offset;
				sim->response_read_count++;
			}
			if ((sim->cmd_late_error_index != SIM_CMD_CRC_NONE) &&
			    (sim->last_cmd == sim->cmd_late_error_index) &&
			    (sim->cmd_late_error_emitted == 0)) {
				/* An error asserted while the response is
				 * being read must still be evaluated before
				 * the status clear. */
				sim->error_int |= GTA4L_EMMC_INT_ERR_CMD_CRC;
				sim->cmd_late_error_emitted = 1;
			}
		}
		if (offset == GTA4L_EMMC_REG_PRESENT_STATE) {
			uint32_t value = (uint32_t)sim->sdhci[offset] |
			    ((uint32_t)sim->sdhci[offset + 1u] << 8) |
			    ((uint32_t)sim->sdhci[offset + 2u] << 16) |
			    ((uint32_t)sim->sdhci[offset + 3u] << 24);
			int busy = ((sim->cmd7_busy != 0) ||
			    (sim->mb_dat_inhibit != 0) ||
			    (sim->bus_test_dat_inhibit != 0));

			if (sim->dat0_busy_reads > 0) {
				/* Direct helper scenario: each PRESENT_STATE
				 * read while busy consumes one poll budget. */
				sim->dat0_busy_reads--;
				busy = 1;
			} else if (sim->dat0_never_release != 0) {
				busy = 1;
			}
			if ((sim->dat0_cmd7_busy_valid != 0) &&
			    (sim->last_cmd == GTA4L_EMMC_CMD7) &&
			    (sim->time_us < sim->dat0_cmd7_busy_until_us)) {
				/* The card keeps DAT0 low after a completed
				 * CMD7 until the modeled programming time. */
				busy = 1;
			}
			if (busy != 0) {
				value |= GTA4L_EMMC_PRESENT_DAT_INHIBIT;
				value &= ~GTA4L_EMMC_PRESENT_DAT0;
			} else {
				value |= GTA4L_EMMC_PRESENT_DAT0;
			}
			if (sim->cmd_inhibit != 0) {
				value |= GTA4L_EMMC_PRESENT_CMD_INHIBIT;
			}
			if (sim->buffer_ready != 0) {
				value |=
				    GTA4L_EMMC_PRESENT_BUFFER_READ_READY;
			}
			if ((sim->write_active != 0) &&
			    (sim->write_fifo_stall == 0) &&
			    ((sim->write_fifo_stall_after == 0u) ||
			    (sim->write_words < sim->write_fifo_stall_after)) &&
			    (sim->write_words <
			    (GTA4L_EMMC_BLOCK_BYTES / 4u))) {
				value |=
				    GTA4L_EMMC_PRESENT_BUFFER_WRITE_READY;
			}
			return value;
		}
		return (uint32_t)sim->sdhci[offset] |
		    ((uint32_t)sim->sdhci[offset + 1u] << 8) |
		    ((uint32_t)sim->sdhci[offset + 2u] << 16) |
		    ((uint32_t)sim->sdhci[offset + 3u] << 24);
	}
	if (space == GTA4L_EMMC_SPACE_GCC) {
		uint32_t value;

		if (!sim_region_ok(offset, 4u, SIM_GCC_WORDS * 4u)) {
			sim->access_violation = 1;
			return 0;
		}
		value = sim->gcc[offset / 4u];
		/* The core establishes that a branch clock is running by
		 * reading its CBCR after the block reset. Count only a
		 * post-reset read that observes enable set and CLK_OFF
		 * clear; a write alone is not a verification. */
		if ((sim->trace_armed != 0) &&
		    (sim->bcr_deasserted != 0) &&
		    ((offset == SIM_GCC_APPS_CBCR) ||
		    (offset == SIM_GCC_AHB_CBCR)) &&
		    ((value & SIM_CBCR_CLOCK_ENABLE) != 0) &&
		    ((value & SIM_CBCR_CLK_OFF) == 0)) {
			if (offset == SIM_GCC_APPS_CBCR) {
				sim->apps_branch_enabled = 1;
			} else {
				sim->ahb_branch_enabled = 1;
			}
		}
		return value;
	}
	if (space == GTA4L_EMMC_SPACE_TLMM) {
		if (!sim_region_ok(offset, 4u, SIM_TLMM_WORDS * 4u)) {
			sim->access_violation = 1;
			return 0;
		}
		return sim->tlmm[offset / 4u];
	}
	return 0;
}

static void
sim_write8(void *context, uint32_t space, uint32_t offset, uint8_t value)
{
	struct sim *sim = (struct sim *)context;

	if (space == GTA4L_EMMC_SPACE_SDHCI) {
		sim_note_sdhci_access(sim);
		if (!sim_sdhci_width_ok(offset, 1u)) {
			sim->access_violation = 1;
			return;
		}
		sim->sdhci[offset] = value;
		if (offset == GTA4L_EMMC_REG_SOFTWARE_RESET) {
			sim->reset_written = 1;
			if ((value & GTA4L_EMMC_RESET_ALL) != 0) {
				if (!sim->reset_timeout) {
					sim->sdhci[offset] = 0;
					sim->bus_test_dat_inhibit = 0;
					/* RESET_ALL resets HOST_CONTROL2 in
					 * hardware, so a later init sees
					 * VDD_180 clear and raises the IO
					 * request again. A controller that
					 * keeps the bit across reset is
					 * modelled separately. */
					if (sim->preserve_host_control2 == 0) {
						sim->sdhci[
						    GTA4L_EMMC_REG_HOST_CONTROL2]
						    = 0;
						sim->sdhci[
						    GTA4L_EMMC_REG_HOST_CONTROL2 +
						    1u] = 0;
					}
				}
			} else if ((value & GTA4L_EMMC_RESET_CMD) != 0) {
				/* The command reset is self-clearing and frees the
				 * command line; the data reset is separate. */
				if (!sim->reset_timeout) {
					sim->sdhci[offset] = 0;
					sim->cmd_inhibit = 0;
					sim->reset_cmd_count++;
				}
			} else if ((value & GTA4L_EMMC_RESET_DATA) != 0) {
				/* The data-circuit reset is self-clearing and
				 * clears the data inhibit; the two fault knobs
				 * model a stuck bit and a surviving inhibit. */
				if (!sim->bus_test_reset_stuck) {
					sim->sdhci[offset] = 0;
					if (!sim->bus_test_reset_no_inhibit_clear) {
						sim->bus_test_dat_inhibit = 0;
						/* A data reset also ends the modeled
						 * multi-block DAT hold; without this
						 * an auto-CMD12 fault could not be
						 * cleared. */
						sim->mb_dat_inhibit = 0;
						sim->mb_active = 0;
					}
				}
			}
		}
		if (offset == GTA4L_EMMC_REG_POWER_CONTROL) {
			sim->power_written = 1;
			if ((value & GTA4L_EMMC_POWER_BUS_POWER) != 0) {
				if (sim->power_no_request != 0) {
					sim->pwr_status = 0;
				} else if (sim->power_off != 0) {
					sim->pwr_status |=
					    GTA4L_EMMC_PWRCTL_BUS_OFF;
				} else if ((sim->power_io_only == 0) &&
				    (sim->power_delayed_bus == 0) &&
				    (sim->power_late_bus_only == 0)) {
					sim->pwr_status |=
					    GTA4L_EMMC_PWRCTL_BUS_ON;
				}
			}
		}
		return;
	}
	if (space == GTA4L_EMMC_SPACE_GCC) {
		uint32_t shift = (offset & 3u) * 8u;
		uint32_t mask = 0xFFu << shift;

		if (!sim_region_ok(offset, 1u, SIM_GCC_WORDS * 4u)) {
			sim->access_violation = 1;
			return;
		}
		sim->gcc[offset / 4u] = (sim->gcc[offset / 4u] & ~mask) |
		    ((uint32_t)value << shift);
		return;
	}
	if (space == GTA4L_EMMC_SPACE_TLMM) {
		uint32_t shift = (offset & 3u) * 8u;
		uint32_t mask = 0xFFu << shift;

		if (!sim_region_ok(offset, 1u, SIM_TLMM_WORDS * 4u)) {
			sim->access_violation = 1;
			return;
		}
		sim->tlmm[offset / 4u] = (sim->tlmm[offset / 4u] & ~mask) |
		    ((uint32_t)value << shift);
		return;
	}
}

static void
sim_write32(void *context, uint32_t space, uint32_t offset, uint32_t value);

static void
sim_fill_ext_csd(struct sim *sim)
{
	uint32_t count = sim->sector_count;

	memset(sim->ext_csd, 0, sizeof(sim->ext_csd));
	sim->ext_csd[GTA4L_EMMC_EXT_CSD_REV_OFF] = 8;
	sim->ext_csd[SIM_BUS_WIDTH_OFF] = 0;
	sim->ext_csd[GTA4L_EMMC_EXT_CSD_DATA_SECTOR_SIZE_OFF] =
	    (uint8_t)(sim->data_sector_4k ? 1 : sim->data_sector_size_code);
	sim->ext_csd[GTA4L_EMMC_EXT_CSD_PARTITION_CONFIG_OFF] =
	    (uint8_t)sim->partition_config;
	sim->ext_csd[GTA4L_EMMC_EXT_CSD_SEC_COUNT_OFF + 0] =
	    (uint8_t)(count & 0xFFu);
	sim->ext_csd[GTA4L_EMMC_EXT_CSD_SEC_COUNT_OFF + 1] =
	    (uint8_t)((count >> 8) & 0xFFu);
	sim->ext_csd[GTA4L_EMMC_EXT_CSD_SEC_COUNT_OFF + 2] =
	    (uint8_t)((count >> 16) & 0xFFu);
	sim->ext_csd[GTA4L_EMMC_EXT_CSD_SEC_COUNT_OFF + 3] =
	    (uint8_t)((count >> 24) & 0xFFu);
}

static uint8_t
sim_block_byte(uint32_t lba, uint32_t index)
{
	return (uint8_t)((lba * 7u) + (index * 13u));
}

static void
sim_fill_block(struct sim *sim, uint32_t lba)
{
	uint32_t index;
	uint8_t *bytes = (uint8_t *)sim->buffer_data;

	for (index = 0; index < GTA4L_EMMC_BLOCK_BYTES; index++) {
		bytes[index] = sim_block_byte(lba, index);
	}
	sim->buffer_ready = 1;
}

static void
sim_fill_words(struct sim *sim, const uint8_t *bytes)
{
	uint32_t index;

	for (index = 0; index < GTA4L_EMMC_BLOCK_BYTES; index += 4u) {
		sim->buffer_data[index / 4u] =
		    (uint32_t)bytes[index] |
		    ((uint32_t)bytes[index + 1u] << 8) |
		    ((uint32_t)bytes[index + 2u] << 16) |
		    ((uint32_t)bytes[index + 3u] << 24);
	}
	sim->buffer_ready = 1;
}

static void
sim_set_response(struct sim *sim, const uint32_t *words, uint32_t count)
{
	uint32_t index;
	uint32_t reg[4];

	if (count == 4u) {
		/* Encode a normalized 128-bit response into the SDHCI
		 * RESPONSE3..RESPONSE0 register order with a zero CRC byte. */
		reg[3] = words[0] >> 8;
		reg[2] = (words[1] >> 8) | ((words[0] & 0xFFu) << 24);
		reg[1] = (words[2] >> 8) | ((words[1] & 0xFFu) << 24);
		reg[0] = (words[3] >> 8) | ((words[2] & 0xFFu) << 24);
		for (index = 0; index < 4u; index++) {
			sim_write32(sim, GTA4L_EMMC_SPACE_SDHCI,
			    GTA4L_EMMC_REG_RESPONSE + index * 4u, reg[index]);
		}
		return;
	}
	for (index = 0; index < count; index++) {
		sim_write32(sim, GTA4L_EMMC_SPACE_SDHCI,
		    GTA4L_EMMC_REG_RESPONSE + index * 4u, words[index]);
	}
}

/* Store a raw RESPONSE0..3 window exactly as given. */
static void
sim_set_raw_response(struct sim *sim, const uint32_t words[4])
{
	uint32_t index;
	uint32_t offset;

	for (index = 0; index < 4u; index++) {
		uint32_t value = words[index];

		offset = GTA4L_EMMC_REG_RESPONSE + index * 4u;
		sim->sdhci[offset] = (uint8_t)(value & 0xFFu);
		sim->sdhci[offset + 1u] = (uint8_t)((value >> 8) & 0xFFu);
		sim->sdhci[offset + 2u] = (uint8_t)((value >> 16) & 0xFFu);
		sim->sdhci[offset + 3u] = (uint8_t)((value >> 24) & 0xFFu);
	}
}

static void
sim_load_cmd2_response(struct sim *sim)
{
	uint32_t words[4];
	uint32_t raw[4];

	if (sim->cmd2_keep_response != 0) {
		/* Model a controller that does not update the response
		 * registers for this failed command. */
		return;
	}
	if (sim->cmd2_ocr_like_response != 0) {
		/* The 2026-10-31 raw window: OCR-like, origin unconfirmed. */
		raw[0] = 0x00000000u;
		raw[1] = 0x00000000u;
		raw[2] = 0x80000000u;
		raw[3] = 0x00C0FF80u;
		sim_set_raw_response(sim, raw);
		return;
	}
	if (sim->cmd2_normalized_layout != 0) {
		/* Model the cmd2window observation: the controller stores the
		 * CID words in normalized order, with the CRC trailer in the
		 * low byte of the last word. CMD3 later overwrites RESPONSE0,
		 * leaving words 1..3 as the photographed window. */
		raw[0] = sim->cid[0];
		raw[1] = sim->cid[1];
		raw[2] = sim->cid[2];
		raw[3] = (sim->cid[3] & 0xFFFFFF00u) | 0x78u;
		sim_set_raw_response(sim, raw);
		return;
	}
	words[0] = sim->bad_cid ? 0 : sim->cid[0];
	words[1] = sim->bad_cid ? 0 : sim->cid[1];
	words[2] = sim->bad_cid ? 0 : sim->cid[2];
	words[3] = sim->bad_cid ? 0 : sim->cid[3];
	sim_set_response(sim, words, 4);
}

static int
sim_bus_test_width_ok(const struct sim *sim, uint32_t size)
{
	uint32_t width = (uint32_t)sim->ext_csd[SIM_BUS_WIDTH_OFF] & 0x0Fu;
	uint32_t control = (uint32_t)sim->sdhci[GTA4L_EMMC_REG_HOST_CONTROL] &
	    (SIM_HOST_CONTROL_4BIT | SIM_HOST_CONTROL_8BIT);

	/* Both the card field and the SDHCI host width must select the same
	 * lane count as the programmed block size. The 1-bit form uses the
	 * 4-byte PIO block and no HOST_CONTROL width bits. */
	if ((width == 0u) && (size == SIM_BUS_TEST_4_BYTES)) {
		return control == 0u;
	}
	if ((width == 1u) && (size == SIM_BUS_TEST_4_BYTES)) {
		return control == SIM_HOST_CONTROL_4BIT;
	}
	if ((width == 2u) && (size == SIM_BUS_TEST_8_BYTES)) {
		return control == SIM_HOST_CONTROL_8BIT;
	}
	return 0;
}

static int
sim_cmd6_argument_ok(uint32_t argument)
{
	uint32_t index = (argument >> 16) & 0xFFu;
	uint32_t value = (argument >> 8) & 0xFFu;
	uint32_t set = argument & 0xFFu;

	/* The JEDEC application note writes the argument as 0x03B7_0100
	 * (Cmd Set field zero); Linux sets EXT_CSD_CMD_SET_NORMAL (1). The
	 * spec ignores Cmd Set for an EXT_CSD write, so accept both. */
	if ((argument & 0x03000000u) != SIM_SWITCH_ACCESS) {
		return 0;
	}
	if (index == SIM_BUS_WIDTH_OFF) {
		return value <= 2u && set <= 1u;
	}
	if (index == SIM_HS_TIMING_OFF) {
		return value <= 1u && set <= 1u;
	}
	return 0;
}

static int
sim_command_ok(struct sim *sim, uint32_t index, uint32_t argument,
    uint16_t flags)
{
	uint32_t response_type = flags & 0x3u;
	uint32_t checks = flags & (SIM_CMD_CRC | SIM_CMD_INDEX);
	int data = (flags & SIM_CMD_DATA) != 0;
	int read = (sim->transfer_mode & SIM_TM_READ) != 0;
	int block_count_en =
	    (sim->transfer_mode & SIM_TM_BLOCK_COUNT_EN) != 0;
	int multi = (sim->transfer_mode & SIM_TM_MULTI) != 0;

	switch (index) {
	case GTA4L_EMMC_CMD0:
		return response_type == 0u && data == 0 && checks == 0u;
	case GTA4L_EMMC_CMD1:
		/* R3 responses are not CRC checked. */
		return response_type == 2u && data == 0 && checks == 0u;
	case GTA4L_EMMC_CMD2:
		return response_type == 1u && data == 0 &&
		    checks == SIM_CMD_CRC;
	case GTA4L_EMMC_CMD3:
		return response_type == 2u && data == 0 &&
		    checks == (SIM_CMD_CRC | SIM_CMD_INDEX) &&
		    ((argument >> 16) != 0u);
	case SIM_CMD6:
		return response_type == 2u && data == 0 &&
		    checks == (SIM_CMD_CRC | SIM_CMD_INDEX) &&
		    sim_cmd6_argument_ok(argument);
	case SIM_CMD14:
		return response_type == 2u && data != 0 && read &&
		    checks == (SIM_CMD_CRC | SIM_CMD_INDEX) &&
		    block_count_en && sim->block_count == 1u &&
		    argument == 0u && sim_bus_test_width_ok(sim,
		    sim->block_size);
	case SIM_CMD19:
		return response_type == 2u && data != 0 && !read &&
		    checks == (SIM_CMD_CRC | SIM_CMD_INDEX) &&
		    block_count_en && sim->block_count == 1u &&
		    argument == 0u && sim_bus_test_width_ok(sim,
		    sim->block_size);
	case GTA4L_EMMC_CMD24:
		return response_type == 2u && data != 0 && !read &&
		    checks == (SIM_CMD_CRC | SIM_CMD_INDEX) &&
		    block_count_en && sim->block_size ==
		    GTA4L_EMMC_BLOCK_BYTES && sim->block_count == 1u &&
		    argument < sim->sector_count;
	case GTA4L_EMMC_CMD23:
		return response_type == 2u && data == 0 &&
		    checks == (SIM_CMD_CRC | SIM_CMD_INDEX) &&
		    argument >= 1u &&
		    argument <= GTA4L_EMMC_MAX_MULTI_BLOCKS;
	case GTA4L_EMMC_CMD25:
		return response_type == 2u && data != 0 && !read && multi &&
		    checks == (SIM_CMD_CRC | SIM_CMD_INDEX) &&
		    block_count_en && sim->block_size ==
		    GTA4L_EMMC_BLOCK_BYTES &&
		    sim->block_count > 1u &&
		    sim->block_count <= GTA4L_EMMC_MAX_MULTI_BLOCKS &&
		    argument < sim->sector_count &&
		    ((uint64_t)argument + sim->block_count) <=
		    (uint64_t)sim->sector_count &&
		    sim->cmd23_count == sim->block_count;
	case GTA4L_EMMC_CMD7:
		return response_type == 3u && data == 0 &&
		    checks == (SIM_CMD_CRC | SIM_CMD_INDEX) &&
		    ((argument >> 16) == sim->rca);
	case GTA4L_EMMC_CMD9:
		return response_type == 1u && data == 0 &&
		    checks == SIM_CMD_CRC &&
		    ((argument >> 16) == sim->rca);
	case GTA4L_EMMC_CMD13:
		return response_type == 2u && data == 0 &&
		    checks == (SIM_CMD_CRC | SIM_CMD_INDEX) &&
		    ((argument >> 16) == sim->rca);
	case GTA4L_EMMC_CMD8:
		return response_type == 2u && data != 0 && read &&
		    checks == (SIM_CMD_CRC | SIM_CMD_INDEX) &&
		    block_count_en && sim->block_size == 512u &&
		    sim->block_count == 1u;
	case GTA4L_EMMC_CMD17:
		return response_type == 2u && data != 0 && read &&
		    checks == (SIM_CMD_CRC | SIM_CMD_INDEX) &&
		    block_count_en && sim->block_size == 512u &&
		    sim->block_count == 1u &&
		    argument < sim->sector_count;
	case GTA4L_EMMC_CMD18:
		return response_type == 2u && data != 0 && read && multi &&
		    checks == (SIM_CMD_CRC | SIM_CMD_INDEX) &&
		    block_count_en && sim->block_size == 512u &&
		    sim->block_count > 1u &&
		    argument < sim->sector_count &&
		    ((uint64_t)argument + sim->block_count) <=
		    (uint64_t)sim->sector_count;
	case GTA4L_EMMC_CMD12:
		return response_type == 3u && data == 0 &&
		    checks == (SIM_CMD_CRC | SIM_CMD_INDEX) &&
		    argument == 0u;
	default:
		return 0;
	}
}

#define SIM_INT_ERR_ADMA 0x0200u

static void
sim_adma_fail(struct sim *sim, uint32_t status, uint32_t address)
{
	sim->error_int |= SIM_INT_ERR_ADMA;
	sim->adma_error_status = status;
	sim->adma_sys_addr = address;
	sim->sdhci[GTA4L_EMMC_REG_ADMA_ERROR_STATUS] = (uint8_t)status;
	sim->sdhci[GTA4L_EMMC_REG_ADMA_SYS_ADDR] =
	    (uint8_t)(address & 0xFFu);
	sim->sdhci[GTA4L_EMMC_REG_ADMA_SYS_ADDR + 1u] =
	    (uint8_t)((address >> 8) & 0xFFu);
	sim->sdhci[GTA4L_EMMC_REG_ADMA_SYS_ADDR + 2u] =
	    (uint8_t)((address >> 16) & 0xFFu);
	sim->sdhci[GTA4L_EMMC_REG_ADMA_SYS_ADDR + 3u] =
	    (uint8_t)((address >> 24) & 0xFFu);
	sim->mb_active = 0;
}

/* Raise the withheld ADMA completion or error once its time is reached. */
static void
sim_apply_adma_events(struct sim *sim)
{
	if ((sim->adma_tc_due_us != 0u) &&
	    (sim->time_us >= sim->adma_tc_due_us)) {
		sim->adma_tc_due_us = 0u;
		sim->normal_int |= GTA4L_EMMC_INT_TC;
	}
	if ((sim->adma_irq_error_due_us != 0u) &&
	    (sim->time_us >= sim->adma_irq_error_due_us)) {
		sim->adma_irq_error_due_us = 0u;
		sim->error_int |= GTA4L_EMMC_INT_ERR_DATA_CRC;
	}
}

/* Completion of a successful ADMA2 copy: TC now, after the programmed
 * delay, or a delayed data CRC error in place of TC. */
static void
sim_adma_complete(struct sim *sim)
{
	if (sim->adma_irq_error_delay_us != 0u) {
		sim->adma_irq_error_due_us = sim->time_us +
		    sim->adma_irq_error_delay_us;
	} else if (sim->adma_tc_delay_us != 0u) {
		sim->adma_tc_due_us = sim->time_us + sim->adma_tc_delay_us;
	} else {
		sim->normal_int |= GTA4L_EMMC_INT_TC;
	}
}

/* Copy the modeled card data into the descriptor destinations. The scenario
 * registers the table and destination as physical regions; an unmapped
 * address, a bad length or an injected descriptor fault sets the ADMA error
 * bit and leaves TC clear, exactly as the core expects. */
/* Direction-aware ADMA2 write model. The descriptor table points at the
 * caller's cleaned bounce buffer; copy each 512-byte block into the same
 * PIO write capture the CMD25 scenarios already inspect. */
static void
sim_adma_write_transfer(struct sim *sim, uint32_t argument)
{
	uint8_t *table;
	uint8_t *source;
	uint32_t index = 0;
	uint32_t total = 0;
	uint32_t entry_address;
	uint32_t offset;
	uint32_t length;
	uint32_t attribute;
	uint32_t expected = sim->block_count * GTA4L_EMMC_BLOCK_BYTES;

	(void)argument;
	if (expected > sizeof(sim->write_multi)) {
		sim_adma_fail(sim, SIM_ADMA_ERR_LENGTH, sim->adma_sys_addr);
		return;
	}
	table = sim_dma_lookup(sim->adma_sys_addr, 8u);
	if (table == 0) {
		sim_adma_fail(sim, SIM_ADMA_ERR_TDAT | SIM_ADMA_ERR_LENGTH,
		    sim->adma_sys_addr);
		return;
	}
	while (index < 512u) {
		attribute = (uint32_t)table[index * 8u] |
		    ((uint32_t)table[index * 8u + 1u] << 8);
		length = (uint32_t)table[index * 8u + 2u] |
		    ((uint32_t)table[index * 8u + 3u] << 8);
		entry_address = (uint32_t)table[index * 8u + 4u] |
		    ((uint32_t)table[index * 8u + 5u] << 8) |
		    ((uint32_t)table[index * 8u + 6u] << 16) |
		    ((uint32_t)table[index * 8u + 7u] << 24);
		if ((attribute & SIM_ADMA_DESC_VALID) == 0u) {
			sim_adma_fail(sim, SIM_ADMA_ERR_TDAT |
			    SIM_ADMA_ERR_LENGTH, sim->adma_sys_addr);
			return;
		}
		if ((sim->adma_error_at >= 0) &&
		    ((uint32_t)sim->adma_error_at == index)) {
			sim_adma_fail(sim, SIM_ADMA_ERR_TDAT,
			    sim->adma_sys_addr + index * 8u);
			return;
		}
		if ((attribute & SIM_ADMA_DESC_ACT_TRAN) == 0u) {
			sim_adma_fail(sim, SIM_ADMA_ERR_TDAT,
			    sim->adma_sys_addr + index * 8u);
			return;
		}
		if (length == 0u) {
			length = 65536u;
		}
		if ((length % GTA4L_EMMC_BLOCK_BYTES) != 0u ||
		    (total + length > expected)) {
			sim_adma_fail(sim, SIM_ADMA_ERR_LENGTH,
			    sim->adma_sys_addr + index * 8u);
			return;
		}
		for (offset = 0; offset < length;
		    offset += GTA4L_EMMC_BLOCK_BYTES) {
			source = sim_dma_lookup(entry_address + offset,
			    GTA4L_EMMC_BLOCK_BYTES);
			if (source == 0) {
				sim_adma_fail(sim, SIM_ADMA_ERR_TDAT,
				    sim->adma_sys_addr + index * 8u);
				return;
			}
			memcpy(&sim->write_multi[total], source,
			    GTA4L_EMMC_BLOCK_BYTES);
			total += GTA4L_EMMC_BLOCK_BYTES;
		}
		index++;
		if ((attribute & SIM_ADMA_DESC_END) != 0u) {
			break;
		}
	}
	if (total != expected) {
		sim_adma_fail(sim, SIM_ADMA_ERR_LENGTH,
		    sim->adma_sys_addr + index * 8u);
		return;
	}
	sim->adma_blocks_copied = total / GTA4L_EMMC_BLOCK_BYTES;
	sim->write_multi_words = total / 4u;
	sim->write_active = 0;
	if (sim->adma_no_tc == 0) {
		sim_adma_complete(sim);
	}
}

static void
sim_adma_transfer(struct sim *sim, uint32_t argument)
{
	uint8_t *table;
	uint8_t *destination;
	uint32_t index = 0;
	uint32_t total = 0;
	uint32_t entry_address;
	uint32_t offset;
	uint32_t length;
	uint32_t attribute;
	uint32_t byte;
	uint32_t expected = sim->block_count * GTA4L_EMMC_BLOCK_BYTES;

	table = sim_dma_lookup(sim->adma_sys_addr, 8u);
	if (table == 0) {
		sim_adma_fail(sim, SIM_ADMA_ERR_TDAT | SIM_ADMA_ERR_LENGTH,
		    sim->adma_sys_addr);
		return;
	}
	while (index < 512u) {
		attribute = (uint32_t)table[index * 8u] |
		    ((uint32_t)table[index * 8u + 1u] << 8);
		length = (uint32_t)table[index * 8u + 2u] |
		    ((uint32_t)table[index * 8u + 3u] << 8);
		entry_address = (uint32_t)table[index * 8u + 4u] |
		    ((uint32_t)table[index * 8u + 5u] << 8) |
		    ((uint32_t)table[index * 8u + 6u] << 16) |
		    ((uint32_t)table[index * 8u + 7u] << 24);
		if ((attribute & SIM_ADMA_DESC_VALID) == 0u) {
			sim_adma_fail(sim, SIM_ADMA_ERR_TDAT |
			    SIM_ADMA_ERR_LENGTH, sim->adma_sys_addr);
			return;
		}
		if ((sim->adma_error_at >= 0) &&
		    ((uint32_t)sim->adma_error_at == index)) {
			sim_adma_fail(sim, SIM_ADMA_ERR_TDAT,
			    sim->adma_sys_addr + index * 8u);
			return;
		}
		if ((attribute & SIM_ADMA_DESC_ACT_TRAN) == 0u) {
			sim_adma_fail(sim, SIM_ADMA_ERR_TDAT,
			    sim->adma_sys_addr + index * 8u);
			return;
		}
		if (length == 0u) {
			length = 65536u;
		}
		if ((length % GTA4L_EMMC_BLOCK_BYTES) != 0u ||
		    (total + length > expected)) {
			sim_adma_fail(sim, SIM_ADMA_ERR_LENGTH,
			    sim->adma_sys_addr + index * 8u);
			return;
		}
		for (offset = 0; offset < length;
		    offset += GTA4L_EMMC_BLOCK_BYTES) {
			destination = sim_dma_lookup(entry_address + offset,
			    GTA4L_EMMC_BLOCK_BYTES);
			if (destination == 0) {
				sim_adma_fail(sim, SIM_ADMA_ERR_TDAT,
				    sim->adma_sys_addr + index * 8u);
				return;
			}
			for (byte = 0; byte < GTA4L_EMMC_BLOCK_BYTES;
			    byte++) {
				destination[byte] = sim_block_byte(
				    argument + (total /
				    GTA4L_EMMC_BLOCK_BYTES), byte);
			}
			if ((sim->adma_corrupt_at >= 0) &&
			    ((uint32_t)sim->adma_corrupt_at ==
			    (total / GTA4L_EMMC_BLOCK_BYTES))) {
				destination[0] ^= 0x5Au;
			}
			total += GTA4L_EMMC_BLOCK_BYTES;
		}
		index++;
		if ((attribute & SIM_ADMA_DESC_END) != 0u) {
			break;
		}
	}
	if (total != expected) {
		sim_adma_fail(sim, SIM_ADMA_ERR_LENGTH,
		    sim->adma_sys_addr + index * 8u);
		return;
	}
	sim->adma_blocks_copied = total / GTA4L_EMMC_BLOCK_BYTES;
	if (sim->auto_cmd12_seen != 0) {
		/* The controller sends CMD12 itself after the last block. */
		sim->mb_dat_inhibit = 0;
		sim->mb_active = 0;
		sim->mb_stop_count++;
		sim->mb_stop_normal_reads = 0;
	}
	if (sim->adma_no_tc == 0) {
		sim_adma_complete(sim);
	}
}

static void
sim_command(struct sim *sim, uint16_t command)
{
	uint32_t index = (command >> 8) & 0x3Fu;
	uint32_t flags = command & 0xFFu;
	uint32_t argument = sim_read32(sim, GTA4L_EMMC_SPACE_SDHCI,
	    GTA4L_EMMC_REG_ARGUMENT);
	uint32_t response = 0x00000900u; /* READY_FOR_DATA | TRAN */
	uint32_t words[4];
	uint64_t cc_time = 0;
	uint64_t tc_time = 0;

	sim_apply_cmd7_events(sim);
	if ((sim->last_cmd == GTA4L_EMMC_CMD7) &&
	    (index != GTA4L_EMMC_CMD7)) {
		if ((sim->cmd7_busy != 0) ||
		    ((sim->cmd7_tc_due != 0) &&
		    (sim->cmd7_tc_observed == 0))) {
			sim->cmd7_early_command = 1;
		}
		sim->cmd7_next_issue_time_us = sim->time_us;
		sim->cmd7_next_index = (int)index;
	}
	sim->last_cmd = index;
	sim->last_cmd_argument = argument;
	sim->cmd_count++;
	if (index == GTA4L_EMMC_CMD3) {
		if (sim->cmd3_count < 4u) {
			sim->cmd3_arguments[sim->cmd3_count] = argument;
		}
		sim->cmd3_count++;
	}
	sim->cmd_clear_count = sim->error_clear_count;
	sim->cmd_issue_clear[index] = sim->error_clear_count;
	if (index < 64u) {
		sim->cmd_issue_time_us[index] = sim->time_us;
	}
	sim->buffer_index = 0;
	if (index == GTA4L_EMMC_CMD0) {
		sim->cmd0_time_us = sim->time_us;
	}
	if ((index == GTA4L_EMMC_CMD1) && (sim->cmd1_seen == 0)) {
		sim->cmd1_time_us = sim->time_us;
		sim->cmd1_seen = 1;
	}
	if (index == GTA4L_EMMC_CMD1) {
		if (sim->cmd1_attempt_count < 4u) {
			sim->cmd1_attempt_time_us[sim->cmd1_attempt_count] =
			    sim->time_us;
		}
		sim->cmd1_attempt_count++;
	}
	if (index == GTA4L_EMMC_CMD2) {
		sim->cmd2_time_us = sim->time_us;
	}
	if (index == GTA4L_EMMC_CMD12) {
		/* Count the stop attempt even when the encoding or an injected
		 * error rejects it, and end the modeled data phase. A completed
		 * stop command also releases the wedged-write data inhibit:
		 * SDHCI exempts CMD12 from the DAT_INHIBIT entry check because
		 * the command line is free, and the aborted transfer ends with
		 * the stop completion. */
		sim->mb_stop_count++;
		sim->mb_stop_normal_reads = 0;
		sim->mb_active = 0;
		sim->mb_dat_inhibit = 0;
		sim->bus_test_dat_inhibit = 0;
	}

	if (!sim_command_ok(sim, index, argument, (uint16_t)flags)) {
		sim->command_error = 1;
		return;
	}

	if ((sim->cmd_timeout != 0) && (index == GTA4L_EMMC_CMD0)) {
		return;
	}
	if ((index == GTA4L_EMMC_CMD1) &&
	    (sim->cmd1_timeouts_remaining != 0)) {
		sim->cmd1_timeouts_remaining--;
		return;
	}
	if (index == GTA4L_EMMC_CMD2) {
		/* Hypothetical timing model: if the configured CRC-retire
		 * interval has not elapsed since the ready CMD1 response,
		 * latch CMD_CRC without loading a CID. The interval is
		 * measured from that response and is not reset by the
		 * pre-command status clears. */
		if ((sim->cmd1_crc_retire_us != 0) &&
		    (sim->cmd1_crc_retire_pending != 0)) {
			if (sim->time_us < sim->cmd1_ready_time_us +
			    (uint64_t)sim->cmd1_crc_retire_us) {
				sim->error_int |= GTA4L_EMMC_INT_ERR_CMD_CRC;
				return;
			}
			sim->cmd1_crc_retire_pending = 0;
		}
		/* Load the response before an injected CRC error so the
		 * snapshot ordering tests have words to capture. A real
		 * controller may or may not update a bad response; the core
		 * must still treat it as diagnostics only. */
		sim_load_cmd2_response(sim);
	}
	if ((sim->cmd_crc_index != SIM_CMD_CRC_NONE) &&
	    (index == sim->cmd_crc_index)) {
		sim->error_int |= GTA4L_EMMC_INT_ERR_CMD_CRC;
		if (sim->cmd_crc_with_cc != 0) {
			sim->normal_int |= GTA4L_EMMC_INT_CC;
		}
		return;
	}
	if ((sim->cmd_index != 0) && (index == GTA4L_EMMC_CMD3)) {
		sim->error_int |= GTA4L_EMMC_INT_ERR_CMD_INDEX;
		return;
	}

	switch (index) {
	case GTA4L_EMMC_CMD0:
		/* JEDEC GO_IDLE_STATE resets the card's volatile BUS_WIDTH
		 * and HS_TIMING selections, so a warm re-init must identify
		 * at 1-bit even when the previous boot left HS/8-bit. */
		sim->ext_csd[SIM_BUS_WIDTH_OFF] = 0;
		sim->ext_csd[SIM_HS_TIMING_OFF] = 0;
		sim->normal_int |= GTA4L_EMMC_INT_CC;
		break;
	case GTA4L_EMMC_CMD1:
		response = GTA4L_EMMC_OCR_VALUE;
		if (sim->cmd1_not_ready_remaining != 0) {
			/* A completed but not-ready R3 reply. */
			sim->cmd1_not_ready_remaining--;
		} else if (sim->card_never_ready == 0) {
			response |= 0x80000000u;
		}
		if ((response & 0x80000000u) != 0) {
			/* Start the hypothetical CRC-retire timer only for
			 * the ready reply; a not-ready reply never arms it. */
			sim->cmd1_ready_time_us = sim->time_us;
			sim->cmd1_crc_retire_pending = 1;
		}
		sim->normal_int |= GTA4L_EMMC_INT_CC;
		sim_set_response(sim, &response, 1);
		break;
	case GTA4L_EMMC_CMD2:
		sim_load_cmd2_response(sim);
		sim->normal_int |= GTA4L_EMMC_INT_CC;
		break;
	case GTA4L_EMMC_CMD3:
		/* eMMC SET_RELATIVE_ADDR: the host assigns the RCA in the
		 * argument; the response is R1 status. */
		sim->cmd3_argument = argument;
		sim->rca = argument >> 16;
		response = sim->cmd3_identify_status ? 0x00000500u :
		    0x00000900u;
		if ((sim->cmd3_error != 0) ||
		    ((sim->cmd3_r1_error_after > 0) &&
		    (sim->cmd3_count >=
		    (uint32_t)sim->cmd3_r1_error_after))) {
			response |= 0x00000080u;
		}
		sim->cmd3_normal_reads = 0;
		if (sim->cmd3_timeouts_remaining > 0) {
			/* The completion is lost for this attempt only. */
			sim->cmd3_timeouts_remaining--;
		} else if ((sim->cmd3_no_cc == 0) &&
		    (sim->cmd3_late_cc == 0)) {
			sim->normal_int |= GTA4L_EMMC_INT_CC;
		}
		sim_set_response(sim, &response, 1);
		break;
	case GTA4L_EMMC_CMD7:
		sim->cmd7_normal_reads = 0;
		sim->cmd7_error_reads = 0;
		sim->cmd7_script_index = 0;
		sim->cmd7_tc_raised = 0;
		sim->cmd7_cc_observed = 0;
		sim->cmd7_tc_observed = 0;
		sim->cmd7_error_observed = 0;
		sim->cmd7_early_command = 0;
		sim->cmd7_release_time_us = 0;
		sim->cmd7_next_issue_time_us = 0;
		sim->cmd7_next_index = -1;
		sim->cmd7_command_readback = 0;
		sim->response_read_before_cc = 0;
		sim->cmd7_issue_time_us = sim->time_us;
		if (sim->dat0_cmd7_busy_valid != 0) {
			/* Arm the forced DAT0-low window from the real CMD7
			 * issue time: one poll step past the helper bound. */
			sim->dat0_cmd7_busy_until_us = sim->time_us +
			    GTA4L_EMMC_CMD_TIMEOUT_US +
			    GTA4L_EMMC_POLL_STEP_US;
		}
		sim->cmd7_cc_time_valid =
		    ((sim->cmd7_cc_immediate != 0) ||
		    (sim->cmd7_cc_delay >= 0)) ? 1 : 0;
		sim->cmd7_tc_time_valid =
		    ((sim->cmd7_tc_immediate != 0) ||
		    (sim->cmd7_tc_delay >= 0)) ? 1 : 0;
		sim->cmd7_error_time_valid =
		    (sim->cmd7_error_delay >= 0) ? 1 : 0;
		cc_time = sim->time_us;
		tc_time = sim->time_us;
		if ((sim->cmd7_cc_immediate == 0) &&
		    (sim->cmd7_cc_delay >= 0)) {
			cc_time += (uint64_t)sim->cmd7_cc_delay;
		}
		if ((sim->cmd7_tc_immediate == 0) &&
		    (sim->cmd7_tc_delay >= 0)) {
			tc_time += (uint64_t)sim->cmd7_tc_delay;
		}
		sim->cmd7_cc_time_us = cc_time;
		sim->cmd7_tc_time_us = tc_time;
		sim->cmd7_error_time_us = sim->time_us +
		    ((sim->cmd7_error_delay >= 0) ?
		    (uint64_t)sim->cmd7_error_delay : 0);
		sim->cmd7_cc_due = 0;
		sim->cmd7_tc_due = 0;
		sim->cmd7_error_due = 0;
		sim->cmd7_cc_applied = 0;
		if (sim->cmd7_keep_response == 0) {
			if (sim->cmd7_fresh_response != 0) {
				sim_set_raw_response(sim, sim->cmd7_window);
			} else {
				sim_set_response(sim, &response, 1);
			}
		}
		sim_apply_cmd7_events(sim);
		sim->cmd7_busy = (sim->cmd7_tc_due == 0) ? 1 : 0;
		break;
	case GTA4L_EMMC_CMD9:
		words[0] = sim->bad_csd ? 0xFFFFFFFFu : sim->csd[0];
		words[1] = sim->bad_csd ? 0xFFFFFFFFu : sim->csd[1];
		words[2] = sim->bad_csd ? 0xFFFFFFFFu : sim->csd[2];
		words[3] = sim->bad_csd ? 0xFFFFFFFFu : sim->csd[3];
		sim->normal_int |= GTA4L_EMMC_INT_CC;
		sim_set_response(sim, words, 4);
		break;
	case GTA4L_EMMC_CMD13:
		if ((sim->cmd13_timeout_all != 0) ||
		    ((sim->cmd13_timeout_once != 0) &&
		    (sim->cmd13_timeout_count == 0u))) {
			sim->cmd13_timeout_count++;
			break;
		}
		if (sim->cmd13_ready_after != 0u) {
			/* Not ready for the first N polls, then ready. The old
			 * ten-attempt bound failed this even when the card was
			 * making progress. */
			sim->cmd13_ready_after--;
			response = 0x00000800u;
		}
		if (sim->cmd13_never_ready != 0) {
			/* The card reports TRAN but never READY_FOR_DATA,
			 * so a TRAN poll can only end at its own bound. */
			response = 0x00000800u;
		}
		if (sim->bus_width_busy_polls != 0) {
			/* CMD6 completion leaves the card busy: TRAN but not
			 * READY_FOR_DATA until the programmed poll budget is
			 * consumed. */
			sim->bus_width_busy_polls--;
			response = 0x00000800u;
		}
		sim->normal_int |= GTA4L_EMMC_INT_CC;
		sim_set_response(sim, &response, 1);
		break;
	case SIM_CMD6:
		sim->cmd6_count++;
		sim->cmd6_argument = argument;
		if (sim->cmd6_no_cc != 0) {
			/* The command never completes and changes nothing. */
			break;
		}
		if ((sim->bus_width_restore_no_cc != 0) &&
		    (((argument >> 16) & 0xFFu) == SIM_BUS_WIDTH_OFF) &&
		    (((argument >> 8) & 0x0Fu) == 0u)) {
			/* The 1-bit restore CMD6 never completes, so a
			 * rollback that needs it can only end at the caller's
			 * deadline. */
			break;
		}
		sim->normal_int |= GTA4L_EMMC_INT_CC;
		if (sim->bus_width_busy != 0) {
			/* The switch leaves the card busy; CMD13 reports TRAN
			 * without READY_FOR_DATA until this poll budget is
			 * consumed. Armed here so initialization is unaffected. */
			sim->bus_width_busy_polls = 100;
		}
		if (sim->bus_width_switch_error != 0) {
			response |= 0x00000080u; /* SWITCH_ERROR */
		} else if (sim->recover_width_switch_error != 0 &&
		    ((argument >> 16) & 0xFFu) == SIM_BUS_WIDTH_OFF &&
		    sim->ext_csd[SIM_HS_TIMING_OFF] == 0u) {
			/* Fail only the width write of a combined revert,
			 * after the HS write has already cleared byte 185. */
			response |= 0x00000080u;
		} else if (((argument >> 16) & 0xFFu) == SIM_HS_TIMING_OFF) {
			if (sim->hs_timing_stuck == 0) {
				sim->ext_csd[SIM_HS_TIMING_OFF] =
				    (uint8_t)((argument >> 8) & 0x01u);
			}
		} else if ((sim->bus_width_rollback_fail != 0) &&
		    (((argument >> 8) & 0x0Fu) == 0u)) {
			/* The restore CMD6 is refused after a failed
			 * verification, leaving the card framing unknown. */
			response |= 0x00000080u;
		} else if ((sim->bus_width_stuck == 0) &&
		    (sim->bus_width_readback_zero == 0)) {
			sim->ext_csd[SIM_BUS_WIDTH_OFF] =
			    (uint8_t)((argument >> 8) & 0x0Fu);
		}
		sim_set_response(sim, &response, 1);
		break;
	case SIM_CMD19: {
		/* CMD19: the host writes the test pattern. Announce buffer
		 * write readiness now; the port writes complete the transfer
		 * and raise TC. */
		uint32_t index;

		sim->cmd19_count++;
		sim->bus_test_size = sim->block_size;
		sim->bus_test_written_words = 0;
		sim->bus_test_active = 0;
		for (index = 0;
		    index < SIM_BUS_TEST_8_BYTES / 4u; index++) {
			sim->bus_test_pattern[index] = 0;
		}
		sim->normal_int |= GTA4L_EMMC_INT_CC;
		if (sim->bus_test_status_error != 0) {
			response |= 0x00000080u;
		}
		sim_set_response(sim, &response, 1);
		if (sim->bus_test_data_crc != 0) {
			sim->error_int |= GTA4L_EMMC_INT_ERR_DATA_CRC;
			break;
		}
		if (sim->bus_test_data_timeout != 0) {
			break;
		}
		if (sim->bus_test_write_timeout != 0) {
			/* The observed write-phase wedge: CC and
			 * BufferWriteReady latch, the buffer drains, TC never
			 * follows and no error bit is set. The data inhibit
			 * stays raised until a data-circuit reset. */
			sim->bus_test_dat_inhibit = 1;
			sim->normal_int |= SIM_INT_BWR;
			break;
		}
		sim->bus_test_active = 1;
		sim->normal_int |= SIM_INT_BWR;
		break;
	}
	case GTA4L_EMMC_CMD24:
		sim->cmd24_count++;
		sim->normal_int |= GTA4L_EMMC_INT_CC;
		if (sim->write_response_error != 0) {
			response |= 0x00000080u; /* an R1 error class */
		}
		sim_set_response(sim, &response, 1);
		if (sim->write_data_crc != 0) {
			sim->error_int |= GTA4L_EMMC_INT_ERR_DATA_CRC;
			if (sim->write_latch_inhibit != 0) {
				sim->cmd_inhibit = 1;
				sim->bus_test_dat_inhibit = 1;
			}
			break;
		}
		if (sim->write_data_timeout != 0) {
			break;
		}
		sim->write_lba = argument;
		sim->write_words = 0;
		sim->write_active = 1;
		memset(sim->write_sector, 0, sizeof(sim->write_sector));
		sim->normal_int |= SIM_INT_BWR;
		break;
	case GTA4L_EMMC_CMD23:
		sim->cmd23_count = argument;
		sim->normal_int |= GTA4L_EMMC_INT_CC;
		if (sim->cmd23_error != 0) {
			response |= 0x00000080u;
		}
		sim_set_response(sim, &response, 1);
		break;
	case GTA4L_EMMC_CMD25:
		sim->cmd25_count++;
		sim->normal_int |= GTA4L_EMMC_INT_CC;
		if (sim->write_response_error != 0) {
			response |= 0x00000080u;
		}
		sim_set_response(sim, &response, 1);
		if (sim->write_data_crc != 0) {
			sim->error_int |= GTA4L_EMMC_INT_ERR_DATA_CRC;
			if (sim->write_latch_inhibit != 0) {
				sim->cmd_inhibit = 1;
				sim->bus_test_dat_inhibit = 1;
			}
			break;
		}
		if (sim->write_data_timeout != 0) {
			break;
		}
		if (sim->adma_dma_enabled != 0) {
			sim->write_lba = argument;
			sim->write_multi_blocks = sim->block_count;
			sim->write_multi_words = 0;
			sim->write_active = 0;
			memset(sim->write_multi, 0,
			    sizeof(sim->write_multi));
			sim_adma_write_transfer(sim, argument);
			break;
		}
		sim->write_lba = argument;
		sim->write_multi_blocks = sim->block_count;
		sim->write_multi_words = 0;
		sim->write_active = 1;
		memset(sim->write_multi, 0, sizeof(sim->write_multi));
		sim->normal_int |= SIM_INT_BWR;
		break;
	case SIM_CMD14: {
		uint32_t length = sim->bus_test_size;
		uint32_t words = length / 4u;
		uint32_t index;

		sim->cmd14_count++;
		sim->normal_int |= GTA4L_EMMC_INT_CC;
		if (sim->bus_test_read_status != 0) {
			response |= 0x00000080u;
		}
		sim_set_response(sim, &response, 1);
		if (sim->bus_test_read_crc != 0) {
			/* The pattern CRC16 is optional and ignored; the data
			 * is still delivered so the verified bus test can
			 * tolerate the lone CRC indication and compare it. */
			sim->error_int |= GTA4L_EMMC_INT_ERR_DATA_CRC;
		}
		if (sim->bus_test_read_timeout != 0) {
			break;
		}
		if (words > (SIM_BUS_TEST_8_BYTES / 4u)) {
			words = SIM_BUS_TEST_8_BYTES / 4u;
		}
		/* CMD14 returns the complemented pattern of the first len/4
		 * bytes (JEDEC 7.5.4). An injected corrupt word models a
		 * failed data line and is bound to the exact word. */
		for (index = 0; index < words; index++) {
			uint32_t value = ~sim->bus_test_pattern[index];

			if ((sim->bus_test_corrupt_word >= 0) &&
			    ((uint32_t)sim->bus_test_corrupt_word == index)) {
				value ^= sim->bus_test_corrupt_xor;
			}
			sim->buffer_data[index] = value;
		}
		sim->buffer_ready = 1;
		sim->normal_int |= GTA4L_EMMC_INT_BRR;
		sim->normal_int |= GTA4L_EMMC_INT_TC;
		break;
	}
	case GTA4L_EMMC_CMD17:
		sim->normal_int |= GTA4L_EMMC_INT_CC;
		sim_set_response(sim, &response, 1);
		if (sim->data_crc != 0) {
			sim->error_int |= GTA4L_EMMC_INT_ERR_DATA_CRC;
			break;
		}
		if (sim->data_timeout == 0) {
			if (sim->no_brr == 0) {
				sim_fill_block(sim, argument);
				sim->normal_int |= GTA4L_EMMC_INT_BRR;
			}
			if (sim->no_tc == 0) {
				sim->normal_int |= GTA4L_EMMC_INT_TC;
			}
		}
		break;
	case GTA4L_EMMC_CMD18:
		sim->mb_argument = argument;
		sim->mb_issued_block_size = sim->block_size;
		sim->mb_issued_block_count = sim->block_count;
		sim->mb_count = sim->block_count;
		sim->mb_done = 0;
		sim->mb_dat_inhibit = 1;
		sim->mb_active = 0;
		sim->mb_tc_pending = 0;
		sim->mb_last_brr_pending = 0;
		sim->mb_error_pending = 0;
		if (sim->mb_error_delay_us >= 0) {
			sim->mb_error_pending = 1;
			sim->mb_error_due_us = sim->time_us +
			    (uint64_t)sim->mb_error_delay_us;
		}
		sim->normal_int &= (uint16_t)~GTA4L_EMMC_INT_BRR;
		sim->normal_int |= GTA4L_EMMC_INT_CC;
		if (sim->mb_response_error != 0) {
			response |= 0x00000080u;
		}
		sim_set_response(sim, &response, 1);
		if (sim->data_crc != 0) {
			sim->error_int |= GTA4L_EMMC_INT_ERR_DATA_CRC;
			break;
		}
		if (sim->adma_dma_enabled != 0) {
			sim->mb_dat_inhibit = 1;
			sim->mb_active = 0;
			if (sim->data_timeout == 0) {
				sim_adma_transfer(sim, argument);
			}
			break;
		}
		if (sim->data_timeout == 0) {
			sim->mb_active = 1;
			if (sim->no_brr == 0) {
				sim_fill_block(sim, argument);
				sim->normal_int |= GTA4L_EMMC_INT_BRR;
			}
		}
		break;
	case GTA4L_EMMC_CMD12:
		if ((sim->mb_no_cc == 0) && (sim->mb_late_cc == 0)) {
			sim->normal_int |= GTA4L_EMMC_INT_CC;
		}
		if (sim->mb_stop_no_tc == 0) {
			sim->normal_int |= GTA4L_EMMC_INT_TC;
		}
		sim_set_response(sim, &response, 1);
		break;
	case GTA4L_EMMC_CMD8:
		sim->normal_int |= GTA4L_EMMC_INT_CC;
		sim_set_response(sim, &response, 1);
		if (sim->data_crc != 0) {
			sim->error_int |= GTA4L_EMMC_INT_ERR_DATA_CRC;
			break;
		}
		if ((sim->data_timeout == 0) &&
		    !((sim->recover_final_read_timeout != 0) &&
		    (sim->ext_csd[SIM_HS_TIMING_OFF] == 0u) &&
		    ((sim->sdhci[GTA4L_EMMC_REG_HOST_CONTROL] &
		    (SIM_HOST_CONTROL_4BIT | SIM_HOST_CONTROL_8BIT)) == 0u))) {
			if ((sim->no_brr == 0) &&
			    !((sim->recover_final_read_no_brr != 0) &&
			    (sim->ext_csd[SIM_HS_TIMING_OFF] == 0u) &&
			    ((sim->sdhci[GTA4L_EMMC_REG_HOST_CONTROL] &
			    (SIM_HOST_CONTROL_4BIT | SIM_HOST_CONTROL_8BIT)) ==
			    0u))) {
				sim_fill_words(sim, sim->ext_csd);
				if ((sim->bus_width_verify_mismatch != 0) &&
				    ((sim->sdhci[GTA4L_EMMC_REG_HOST_CONTROL] &
				    (SIM_HOST_CONTROL_4BIT |
				    SIM_HOST_CONTROL_8BIT)) != 0u)) {
					/* A read-only properties byte differs:
					 * the data path did not carry the same
					 * card identity at this width. */
					sim->buffer_data[
					    GTA4L_EMMC_EXT_CSD_REV_OFF / 4u] ^=
					    1u << (8u *
					    (GTA4L_EMMC_EXT_CSD_REV_OFF % 4u));
				}
				if (((sim->bus_width_recover_mismatch != 0) ||
				    (sim->bus_width_recover_mismatch_once != 0)) &&
				    ((sim->sdhci[GTA4L_EMMC_REG_HOST_CONTROL] &
				    (SIM_HOST_CONTROL_4BIT |
				    SIM_HOST_CONTROL_8BIT)) == 0u)) {
					/* The recovery verification read at
					 * 1-bit does not carry the baseline
					 * read-only identity. The once
					 * form corrupts only the first attempt. */
					sim->buffer_data[
					    GTA4L_EMMC_EXT_CSD_PROPERTIES_OFF /
					    4u] ^= 1u;
					sim->bus_width_recover_mismatch_once = 0;
				}
				sim->normal_int |= GTA4L_EMMC_INT_BRR;
			}
			if (sim->no_tc == 0) {
				sim->normal_int |= GTA4L_EMMC_INT_TC;
			}
		}
		break;
	default:
		sim->normal_int |= GTA4L_EMMC_INT_CC;
		sim_set_response(sim, &response, 1);
		break;
	}
	if ((sim->irrelevant_tc_valid != 0) &&
	    (index == sim->irrelevant_tc_index)) {
		/* Non-busy response types must ignore TC as a completion. */
		sim->normal_int |= GTA4L_EMMC_INT_TC;
	}
}

static void
sim_write16(void *context, uint32_t space, uint32_t offset, uint16_t value)
{
	struct sim *sim = (struct sim *)context;

	if (space != GTA4L_EMMC_SPACE_SDHCI) {
		uint32_t size = (space == GTA4L_EMMC_SPACE_GCC) ?
		    SIM_GCC_WORDS * 4u : SIM_TLMM_WORDS * 4u;

		if (!sim_region_ok(offset, 2u, size)) {
			sim->access_violation = 1;
			return;
		}
		sim_write8(context, space, offset, (uint8_t)(value & 0xFFu));
		sim_write8(context, space, offset + 1u,
		    (uint8_t)(value >> 8));
		return;
	}
	sim_note_sdhci_access(sim);
	if (!sim_sdhci_width_ok(offset, 2u)) {
		sim->access_violation = 1;
		return;
	}
	if (offset == GTA4L_EMMC_REG_BLOCK_SIZE) {
		sim->block_size = value;
	}
	if (offset == GTA4L_EMMC_REG_BLOCK_COUNT) {
		sim->block_count = value;
	}
	if (offset == GTA4L_EMMC_REG_TRANSFER_MODE) {
		sim->transfer_mode = value;
		sim->adma_dma_enabled = ((value & SIM_TM_DMA_EN) != 0) ? 1 : 0;
		if ((value & SIM_TM_AUTO_CMD12) != 0) {
			sim->auto_cmd12_seen = 1;
		}
	}
	if (offset == GTA4L_EMMC_REG_COMMAND) {
		sim->sdhci[offset] = (uint8_t)(value & 0xFFu);
		sim->sdhci[offset + 1u] = (uint8_t)(value >> 8);
		sim_command(sim, value);
		return;
	}
	if (offset == GTA4L_EMMC_REG_NORMAL_INT_STATUS) {
		sim->normal_int &= (uint16_t)~value;
		if ((sim->cmd3_stale_cc != 0) &&
		    (sim->last_cmd == GTA4L_EMMC_CMD2)) {
			/* The post-CMD2 clear is the first one; the
			 * pre-CMD3 clear is the second. Inject a stale
			 * completion that survives the second clear. */
			sim->cmd2_normal_clear_count++;
			if (sim->cmd2_normal_clear_count == 2u) {
				sim->normal_int |= GTA4L_EMMC_INT_CC;
			}
		}
		if ((sim->cmd7_stale_status != 0) &&
		    (sim->last_cmd == GTA4L_EMMC_CMD9)) {
			/* Inject after the CMD9 tail clear; the CMD7
			 * pre-command clear must remove it. */
			sim->cmd9_normal_clear_count++;
			if (sim->cmd9_normal_clear_count == 1u) {
				sim->normal_int |= GTA4L_EMMC_INT_CC |
				    GTA4L_EMMC_INT_TC;
			}
		}
		if (sim->clear_response_on_normal_w1c != 0) {
			/* Model a controller that drops the response window
			 * when the normal-status latch is cleared. */
			sim_write32(sim, GTA4L_EMMC_SPACE_SDHCI,
			    GTA4L_EMMC_REG_RESPONSE + 0u, 0u);
			sim_write32(sim, GTA4L_EMMC_SPACE_SDHCI,
			    GTA4L_EMMC_REG_RESPONSE + 4u, 0u);
			sim_write32(sim, GTA4L_EMMC_SPACE_SDHCI,
			    GTA4L_EMMC_REG_RESPONSE + 8u, 0u);
			sim_write32(sim, GTA4L_EMMC_SPACE_SDHCI,
			    GTA4L_EMMC_REG_RESPONSE + 12u, 0u);
		}
		return;
	}
	if (offset == GTA4L_EMMC_REG_ERROR_INT_STATUS) {
		uint16_t pending = (uint16_t)(sim->error_int &
		    GTA4L_EMMC_INT_ERR_CMD_CRC);

		sim->error_int &= (uint16_t)~value;
		sim->error_clear_count++;
		if ((sim->cmd7_stale_status != 0) &&
		    (sim->last_cmd == GTA4L_EMMC_CMD9) &&
		    (sim->cmd9_normal_clear_count == 1u)) {
			/* Stale error latched after the CMD9 tail clear. */
			sim->error_int |= GTA4L_EMMC_INT_ERR_CMD_CRC;
		}
		if ((sim->clear_response_on_w1c != 0) &&
		    ((value & pending) != 0)) {
			/* A real controller may invalidate the response with
			 * the latch clear. The snapshot must already exist. */
			sim_write32(sim, GTA4L_EMMC_SPACE_SDHCI,
			    GTA4L_EMMC_REG_RESPONSE + 0u, 0u);
			sim_write32(sim, GTA4L_EMMC_SPACE_SDHCI,
			    GTA4L_EMMC_REG_RESPONSE + 4u, 0u);
			sim_write32(sim, GTA4L_EMMC_SPACE_SDHCI,
			    GTA4L_EMMC_REG_RESPONSE + 8u, 0u);
			sim_write32(sim, GTA4L_EMMC_SPACE_SDHCI,
			    GTA4L_EMMC_REG_RESPONSE + 12u, 0u);
		}
		return;
	}
	if (offset == GTA4L_EMMC_REG_NORMAL_INT_ENABLE) {
		sim->normal_enable = value;
		return;
	}
	if (offset == GTA4L_EMMC_REG_ERROR_INT_ENABLE) {
		sim->error_enable = value;
		return;
	}
	if (offset == GTA4L_EMMC_REG_NORMAL_INT_SIGNAL) {
		sim->normal_signal = value;
		return;
	}
	if (offset == GTA4L_EMMC_REG_ERROR_INT_SIGNAL) {
		sim->error_signal = value;
		return;
	}
	if (offset == GTA4L_EMMC_REG_CLOCK_CONTROL) {
		sim->sdhci[offset] = (uint8_t)(value & 0xFFu);
		sim->sdhci[offset + 1u] = (uint8_t)(value >> 8);
		if (((value & GTA4L_EMMC_CLOCK_CARD_EN) != 0) &&
		    (sim->power_written == 0)) {
			sim->card_clock_before_power = 1;
		}
		if ((value & GTA4L_EMMC_CLOCK_CARD_EN) != 0) {
			sim->card_clock_enabled = 1;
			sim->card_clock_time_us = sim->time_us;
		}
		if (((value & GTA4L_EMMC_CLOCK_INT_EN) != 0) &&
		    (sim->clock_timeout == 0)) {
			sim->sdhci[offset] |= GTA4L_EMMC_CLOCK_INT_STABLE;
		}
		return;
	}
	if (offset == GTA4L_EMMC_REG_HOST_CONTROL2) {
		uint16_t previous = (uint16_t)(sim->sdhci[offset] |
		    ((uint16_t)sim->sdhci[offset + 1u] << 8));

		sim->sdhci[offset] = (uint8_t)(value & 0xFFu);
		sim->sdhci[offset + 1u] = (uint8_t)(value >> 8);
		/* The controller raises an IO request only when the 1.8 V
		 * signalling bit changes, matching the Linux
		 * sdhci_msm_check_power_status() contract. The wrong-io
		 * scenarios deliberately raise the opposite level. */
		if ((sim->power_io_delayed == 0) &&
		    ((value & SIM_CTRL_VDD_180) !=
		    (previous & SIM_CTRL_VDD_180))) {
			if (sim->power_opposite_io != 0) {
				sim->pwr_status |= GTA4L_EMMC_PWRCTL_IO_LOW |
				    GTA4L_EMMC_PWRCTL_IO_HIGH;
			} else if ((sim->power_wrong_io != 0) ||
			    (sim->power_io_wrong_then_correct != 0)) {
				if ((value & SIM_CTRL_VDD_180) != 0) {
					sim->pwr_status |=
					    GTA4L_EMMC_PWRCTL_IO_HIGH;
				} else {
					sim->pwr_status |=
					    GTA4L_EMMC_PWRCTL_IO_LOW;
				}
			} else if ((value & SIM_CTRL_VDD_180) != 0) {
				sim->pwr_status |= GTA4L_EMMC_PWRCTL_IO_LOW;
			} else {
				sim->pwr_status |= GTA4L_EMMC_PWRCTL_IO_HIGH;
			}
		}
		return;
	}
	sim->sdhci[offset] = (uint8_t)(value & 0xFFu);
	sim->sdhci[offset + 1u] = (uint8_t)(value >> 8);
}

static void
sim_write32(void *context, uint32_t space, uint32_t offset, uint32_t value)
{
	struct sim *sim = (struct sim *)context;

	if (space == GTA4L_EMMC_SPACE_SDHCI) {
		sim_note_sdhci_access(sim);
		if (!sim_sdhci_width_ok(offset, 4u)) {
			sim->access_violation = 1;
			return;
		}
		if (offset == GTA4L_EMMC_REG_ADMA_SYS_ADDR) {
			sim->adma_sys_addr = value;
		}
		if (offset == GTA4L_EMMC_REG_CORE_DLL_CONFIG) {
			uint32_t previous = (uint32_t)sim->sdhci[offset] |
			    ((uint32_t)sim->sdhci[offset + 1u] << 8) |
			    ((uint32_t)sim->sdhci[offset + 2u] << 16) |
			    ((uint32_t)sim->sdhci[offset + 3u] << 24);

			/* The reset must be requested before the DLL is powered
			 * down; a combined or reordered write would hide a
			 * sequence regression that the final bits cannot. */
			if (((value & SIM_DLL_PDN) != 0) &&
			    ((previous & SIM_DLL_PDN) == 0) &&
			    (sim->dll_rst_written == 0)) {
				sim->dll_pdn_before_rst = 1;
			}
			if ((value & SIM_DLL_RST) != 0) {
				sim->dll_rst_written = 1;
			}
			if ((value & SIM_DLL_PDN) != 0) {
				sim->dll_pdn_written = 1;
			}
		}
		if (offset == GTA4L_EMMC_REG_CORE_PWRCTL_CLEAR) {
			sim->last_clear = value;
			if (sim->power_stuck == 0) {
				sim->pwr_status &= ~value;
			}
			return;
		}
		if (offset == GTA4L_EMMC_REG_CORE_PWRCTL_CTL) {
			sim->power_ack = value;
			sim->power_ack_time_us = sim->time_us;
			if ((value & GTA4L_EMMC_PWRCTL_ACK_BUS) != 0) {
				sim->bus_acked = 1;
			}
			/* The acknowledgement reports completion; it does not
			 * clear the request latches. Only CORE_PWRCTL_CLEAR
			 * does that. Inject a request here to prove the ack
			 * cannot erase an uncaptured request. */
			if ((sim->power_io_on_ack != 0) &&
			    (sim->ack_io_injected == 0) &&
			    ((value & GTA4L_EMMC_PWRCTL_ACK_BUS) != 0)) {
				sim->pwr_status |= GTA4L_EMMC_PWRCTL_IO_HIGH;
				sim->ack_io_injected = 1;
			}
			return;
		}
		if (offset == GTA4L_EMMC_REG_BUFFER_DATA_PORT) {
			if ((sim->write_active != 0) &&
			    (sim->last_cmd == GTA4L_EMMC_CMD24) &&
			    (sim->write_words <
			    (GTA4L_EMMC_BLOCK_BYTES / 4u))) {
				uint32_t slot = sim->write_words;

				sim->write_sector[slot * 4u] =
				    (uint8_t)(value & 0xFFu);
				sim->write_sector[slot * 4u + 1u] =
				    (uint8_t)((value >> 8) & 0xFFu);
				sim->write_sector[slot * 4u + 2u] =
				    (uint8_t)((value >> 16) & 0xFFu);
				sim->write_sector[slot * 4u + 3u] =
				    (uint8_t)((value >> 24) & 0xFFu);
				sim->write_words++;
				if (sim->write_words ==
				    (GTA4L_EMMC_BLOCK_BYTES / 4u)) {
					sim->write_active = 0;
					sim->normal_int &=
					    (uint16_t)~SIM_INT_BWR;
					if (sim->write_no_tc == 0) {
						sim->normal_int |=
						    GTA4L_EMMC_INT_TC;
					}
				}
			}
			if ((sim->write_active != 0) &&
			    (sim->last_cmd == GTA4L_EMMC_CMD25) &&
			    (sim->write_multi_words <
			    (sim->write_multi_blocks *
			    (GTA4L_EMMC_BLOCK_BYTES / 4u)))) {
				uint32_t slot = sim->write_multi_words;

				sim->write_multi[slot * 4u] =
				    (uint8_t)(value & 0xFFu);
				sim->write_multi[slot * 4u + 1u] =
				    (uint8_t)((value >> 8) & 0xFFu);
				sim->write_multi[slot * 4u + 2u] =
				    (uint8_t)((value >> 16) & 0xFFu);
				sim->write_multi[slot * 4u + 3u] =
				    (uint8_t)((value >> 24) & 0xFFu);
				sim->write_multi_words++;
				if (sim->write_multi_words ==
				    (sim->write_multi_blocks *
				    (GTA4L_EMMC_BLOCK_BYTES / 4u))) {
					sim->write_active = 0;
					sim->normal_int &=
					    (uint16_t)~SIM_INT_BWR;
					if (sim->write_no_tc == 0) {
						sim->normal_int |=
						    GTA4L_EMMC_INT_TC;
					}
				}
			}
			if (((sim->bus_test_active != 0) ||
			    ((sim->bus_test_write_timeout != 0) &&
			    (sim->last_cmd == GTA4L_EMMC_CMD19))) &&
			    (sim->bus_test_written_words <
			    (sim->bus_test_size / 4u))) {
				uint32_t slot = sim->bus_test_written_words;
				uint32_t expected;

				sim->bus_test_pattern[slot] = value;
				sim->bus_test_written_words++;
				/* The pattern is protocol-fixed, not derived
				 * from the header, so a mutated core pattern
				 * is rejected instead of echoed back. */
				if ((sim->bus_test_size ==
				    SIM_BUS_TEST_4_BYTES) && (slot == 0u)) {
					expected = 0x0000005Au;
				} else if ((sim->bus_test_size ==
				    SIM_BUS_TEST_8_BYTES) && (slot == 0u)) {
					expected = 0x0000AA55u;
				} else {
					expected = 0u;
				}
				if (value != expected) {
					sim->bus_test_pattern_error = 1;
				}
				if (sim->bus_test_written_words ==
				    (sim->bus_test_size / 4u)) {
					if (sim->bus_test_write_timeout != 0) {
						/* BWR stays latched and TC
						 * never follows. */
					} else {
						sim->bus_test_active = 0;
						sim->normal_int &=
						    (uint16_t)~SIM_INT_BWR;
						sim->normal_int |=
						    GTA4L_EMMC_INT_TC;
					}
				}
			}
			return;
		}
		sim->sdhci[offset] = (uint8_t)(value & 0xFFu);
		sim->sdhci[offset + 1u] = (uint8_t)((value >> 8) & 0xFFu);
		sim->sdhci[offset + 2u] = (uint8_t)((value >> 16) & 0xFFu);
		sim->sdhci[offset + 3u] = (uint8_t)((value >> 24) & 0xFFu);
		return;
	}
	if (space == GTA4L_EMMC_SPACE_GCC) {
		if (!sim_region_ok(offset, 4u, SIM_GCC_WORDS * 4u)) {
			sim->access_violation = 1;
			return;
		}
		sim->gcc[offset / 4u] = value;
		if (offset == SIM_GCC_BCR) {
			if ((value & SIM_BCR_BLOCK_RESET) != 0) {
				if (sim->bcr_assert_pending != 0) {
					sim->bcr_reasserted = 1;
				}
				if (sim->bcr_asserted == 0) {
					sim->bcr_assert_time_us =
					    sim->time_us;
				}
				sim->bcr_asserted = 1;
				sim->bcr_assert_pending = 1;
				sim->bcr_reset = 1;
				/* The block is in reset until the core
				 * re-enables both branches; the reset also
				 * clears the branch enables in hardware. */
				sim->apps_branch_enabled = 0;
				sim->ahb_branch_enabled = 0;
				sim->gcc[SIM_GCC_APPS_CBCR / 4u] =
				    SIM_CBCR_CLK_OFF;
				sim->gcc[SIM_GCC_AHB_CBCR / 4u] =
				    SIM_CBCR_CLK_OFF;
				sim->gcc[offset / 4u] &= ~SIM_BCR_BLOCK_RESET;
			} else if (sim->bcr_assert_pending != 0) {
				sim->bcr_assert_pending = 0;
				sim->bcr_deasserted = 1;
				sim->bcr_pulse_us =
				    sim->time_us - sim->bcr_assert_time_us;
				if (sim->bcr_pulse_us < SIM_BCR_DELAY_US) {
					sim->bcr_short_pulse = 1;
				}
			}
		}
		if ((offset == SIM_GCC_APPS_CBCR) ||
		    (offset == SIM_GCC_AHB_CBCR)) {
			sim->branch_writes++;
			if ((value & SIM_CBCR_CLOCK_ENABLE) != 0) {
				/* An injected branch failure keeps the clock
				 * off no matter how often the core writes the
				 * enable bit, so the bounded wait must expire
				 * and the core must report ERR_CLOCK. */
				if (((offset == SIM_GCC_APPS_CBCR) &&
				    (sim->apps_branch_fail != 0)) ||
				    ((offset == SIM_GCC_AHB_CBCR) &&
				    (sim->ahb_branch_fail != 0))) {
					sim->gcc[offset / 4u] |=
					    SIM_CBCR_CLK_OFF;
				} else {
					sim->gcc[offset / 4u] &=
					    ~SIM_CBCR_CLK_OFF;
				}
			} else {
				sim->gcc[offset / 4u] |= SIM_CBCR_CLK_OFF;
				if (offset == SIM_GCC_APPS_CBCR) {
					sim->apps_branch_enabled = 0;
				} else {
					sim->ahb_branch_enabled = 0;
				}
			}
		}
		if (offset == SIM_GCC_APPS_CMD) {
			if ((value & SIM_RCG_CMD_UPDATE) != 0) {
				if (sim->rcg_busy == 0) {
					sim->gcc[offset / 4u] &=
					    ~SIM_RCG_CMD_UPDATE;
				}
			}
		}
		return;
	}
	if (space == GTA4L_EMMC_SPACE_TLMM) {
		if (!sim_region_ok(offset, 4u, SIM_TLMM_WORDS * 4u)) {
			sim->access_violation = 1;
			return;
		}
		sim->tlmm[offset / 4u] = value;
	}
}

static void
sim_barrier(void *context)
{
	(void)context;
}

static void
sim_delay_us(void *context, uint32_t microseconds)
{
	struct sim *sim = (struct sim *)context;

	sim->time_us += microseconds;
	sim_apply_mb_events(sim);
	sim_apply_adma_events(sim);
}

static uint64_t
sim_counter(void *context)
{
	struct sim *sim = (struct sim *)context;

	return sim->time_us;
}

static void
sim_log(void *context, uint32_t event, uint32_t a, uint32_t b)
{
	struct sim *sim = (struct sim *)context;

	if (sim->log_count < SIM_MAX_LOG) {
		sim->log_event[sim->log_count] = event;
		sim->log_a[sim->log_count] = a;
		sim->log_b[sim->log_count] = b;
		sim->log_count++;
	}
}

#define SIM_IRQ_WORKING 1
#define SIM_IRQ_LOST    2
#define SIM_IRQ_REFUSED 3
#define SIM_IRQ_EARLY   4

static int
sim_irq_line(const struct sim *sim)
{
	return ((sim->normal_int & sim->normal_signal) != 0u) ||
	    ((sim->error_int & sim->error_signal) != 0u);
}

/* Board handler model: mask both signal enables, keep the status. */
static void
sim_irq_fire(struct sim *sim)
{
	sim->normal_signal = 0;
	sim->error_signal = 0;
	sim->irq_sequence++;
	sim->irq_fired++;
}

static int
sim_irq_begin(void *context, uint32_t *sequence)
{
	struct sim *sim = (struct sim *)context;

	sim->irq_begin_calls++;
	if (sim->irq_mode == SIM_IRQ_REFUSED) {
		return 0;
	}
	*sequence = sim->irq_sequence;
	return 1;
}

/* Sleep model in 10 us steps of simulated time. The line is level: a
 * condition already latched when the enables are armed fires at once.
 * SIM_IRQ_EARLY also moves the sequence between begin and the sleep, as an
 * unrelated interrupt would, to show the core treats that as a wake and
 * re-reads the status. */
static int
sim_irq_wait(void *context, uint32_t sequence, uint32_t timeout_us)
{
	struct sim *sim = (struct sim *)context;
	uint32_t waited = 0;

	sim->irq_wait_calls++;
	if (((sim->normal_signal & ~(GTA4L_EMMC_INT_CC |
	    GTA4L_EMMC_INT_TC)) != 0u) || ((sim->normal_signal &
	    GTA4L_EMMC_INT_TC) == 0u) ||
	    (sim->error_signal != GTA4L_EMMC_INT_ERR_MASK)) {
		sim->irq_bad_arm++;
	}
	if (((sim->normal_signal & GTA4L_EMMC_INT_CC) != 0u) &&
	    ((sim->normal_int & GTA4L_EMMC_INT_CC) != 0u)) {
		sim->irq_cc_rearmed++;
	}
	if ((sim->irq_mode == SIM_IRQ_EARLY) && ((sim->irq_wait_calls & 1u)
	    != 0u)) {
		sim->irq_sequence++;
		sim->irq_early++;
	}
	for (;;) {
		if ((sim->irq_mode != SIM_IRQ_LOST) && sim_irq_line(sim)) {
			sim_irq_fire(sim);
			break;
		}
		if ((sim->irq_sequence != sequence) || (waited >= timeout_us)) {
			break;
		}
		sim_delay_us(sim, GTA4L_EMMC_POLL_STEP_US);
		waited += GTA4L_EMMC_POLL_STEP_US;
	}
	return sim->irq_sequence != sequence;
}

static const struct gta4l_emmc_ops sim_ops = {
	.read8 = sim_read8,
	.read16 = sim_read16,
	.read32 = sim_read32,
	.write8 = sim_write8,
	.write16 = sim_write16,
	.write32 = sim_write32,
	.barrier = sim_barrier,
	.delay_us = sim_delay_us,
	.log = sim_log,
	.counter = sim_counter,
	.irq_begin = sim_irq_begin,
	.irq_wait = sim_irq_wait,
};

static void
sim_init(struct sim *sim)
{
	memset(sim, 0, sizeof(*sim));
	sim->sector_count = 61071360u;
	sim->partition_config = 0u;
	sim->cmd_crc_index = SIM_CMD_CRC_NONE;
	sim->cmd_late_error_index = SIM_CMD_CRC_NONE;
	sim->cmd7_cc_immediate = 1;
	sim->cmd7_tc_immediate = 1;
	sim->cmd7_cc_delay = -1;
	sim->cmd7_tc_delay = -1;
	sim->cmd7_error_delay = -1;
	sim->mb_tc_delay_us = -1;
	sim->mb_last_brr_delay_us = -1;
	sim->mb_error_delay_us = -1;
	sim->adma_error_at = -1;
	sim->adma_corrupt_at = -1;
	sim->bus_test_corrupt_word = -1;
	sim_write32(sim, GTA4L_EMMC_SPACE_SDHCI, GTA4L_EMMC_REG_MCI_VERSION,
	    0x10000072u);
	/* The observed stage-3 vendor value: MCLK default, HC_SELECT_IN=6
	 * with the enable clear. The core must normalize the override bits. */
	sim_write32(sim, GTA4L_EMMC_SPACE_SDHCI,
	    GTA4L_EMMC_REG_CORE_VENDOR_SPEC, SIM_VENDOR_INITIAL);
	sim_write32(sim, GTA4L_EMMC_SPACE_SDHCI,
	    GTA4L_EMMC_REG_CORE_VENDOR_SPEC3, SIM_VENDOR3_PWRSAVE_DLL);
	sim->gcc[SIM_GCC_APPS_CBCR / 4u] = SIM_CBCR_CLOCK_ENABLE;
	sim->gcc[SIM_GCC_AHB_CBCR / 4u] = SIM_CBCR_CLOCK_ENABLE;
	sim->gcc[SIM_GCC_ICE_CBCR / 4u] = SIM_CBCR_CLOCK_ENABLE;
	sim->gcc[SIM_GCC_APPS_CFG / 4u] = 0x00000401u;
	sim->cid[0] = 0x15010044u;
	sim->cid[1] = 0x5836384Du;
	sim->cid[2] = 0x42009005u;
	sim->cid[3] = 0xF4661900u;
	sim->csd[0] = 0xD0270132u;
	sim->csd[1] = 0x0F5903FFu;
	sim->csd[2] = 0xF6DBFFEFu;
	sim->csd[3] = 0x8E404000u;
	sim_fill_ext_csd(sim);
}

static int failures;

static void
check(int condition, const char *message)
{
	if (!condition) {
		fprintf(stderr, "FAIL: %s\n", message);
		failures++;
	}
}

static void
check_block(const struct sim *sim, uint32_t lba, const uint8_t *buffer,
    const char *label)
{	uint32_t index;
	int bad = 0;

	(void)sim;

	for (index = 0; index < GTA4L_EMMC_BLOCK_BYTES; index++) {
		if (buffer[index] != sim_block_byte(lba, index)) {
			bad++;
		}
	}
	if (bad != 0) {
		fprintf(stderr, "FAIL: %s has %u wrong bytes\n", label, bad);
		failures++;
	}
}

static void
check_multi_block(const uint8_t *buffer, uint32_t start, uint32_t count,
    const char *label)
{
	uint32_t block;
	uint32_t index;

	for (block = 0; block < count; block++) {
		for (index = 0; index < GTA4L_EMMC_BLOCK_BYTES; index++) {
			if (buffer[(block * GTA4L_EMMC_BLOCK_BYTES) + index] !=
			    sim_block_byte(start + block, index)) {
				fprintf(stderr,
				    "FAIL: %s block %u byte %u mismatch\n",
				    label, block, index);
				failures++;
				return;
			}
		}
	}
}

static int
scenario_is(const char *name, const char *expected)
{
	return strcmp(name, expected) == 0;
}

/* True when the four logged reads starting at start are one complete
 * RESPONSE0..3 raw window captured while cmd was the last command. */
static int
response_window_at(const struct sim *sim, uint32_t start, uint32_t cmd)
{
	uint32_t index;

	if (start + 4u > sim->response_read_count) {
		return 0;
	}
	for (index = 0; index < 4u; index++) {
		if (sim->response_read_cmd[start + index] != cmd) {
			return 0;
		}
		if (sim->response_read_offset[start + index] !=
		    GTA4L_EMMC_REG_RESPONSE + index * 4u) {
			return 0;
		}
	}
	return 1;
}

/* Find the n-th complete raw window captured while cmd was last issued.
 * Returns the start index or 0xFFFFFFFFu when absent. */
static uint32_t
response_window_find(const struct sim *sim, uint32_t cmd, uint32_t nth)
{
	uint32_t index;
	uint32_t seen = 0;

	for (index = 0; index + 4u <= sim->response_read_count; index++) {
		if (!response_window_at(sim, index, cmd)) {
			continue;
		}
		if (seen == nth) {
			return index;
		}
		seen++;
	}
	return 0xFFFFFFFFu;
}

/* CMD7 normal-status sequences for the bounded-trace semantics regressions.
 * A non-zero value raises BRR; zero clears it. Values past the end repeat the
 * last element, so a sequence can settle into a plateau. */
static const uint32_t cmd7_trace_plateau_script[] = {
	0u, 1u, 0u, 1u, 0u, 1u, 0u, 1u, 1u
};
static const uint32_t cmd7_trace_return_script[] = {
	1u, 0u, 1u, 0u, 1u, 0u, 1u, 0u, 0u
};
static const uint32_t cmd7_terminal_change_script[] = {
	0u, 1u
};

/* Host-only capacity-boundary fixture: call the real bounded store directly.
 * Fill the scheduled area, make one extra scheduled call (must saturate), then
 * store a terminal entry and make a second extra scheduled call. No host or
 * simulator state is involved. */
static void
timeline_store_boundary(void)
{
	struct gta4l_emmc_host host;
	uint32_t index;

	memset(&host, 0, sizeof(host));
	for (index = 0; index < GTA4L_EMMC_CMD3_TIMELINE_SCHEDULES; index++) {
		gta4l_emmc_cmd3_timeline_store_test(&host,
		    GTA4L_EMMC_CMD3_TRACE_SCHEDULED, index, index, 0u,
		    0x1000u + index, (uint64_t)index);
	}
	check(host.cmd3_timeline_count ==
	    GTA4L_EMMC_CMD3_TIMELINE_SCHEDULES,
	    "the boundary fixture did not fill the scheduled capacity");
	check(host.cmd3_timeline_overflow == 0u,
	    "the boundary fixture overflowed at exact capacity");
	gta4l_emmc_cmd3_timeline_store_test(&host,
	    GTA4L_EMMC_CMD3_TRACE_SCHEDULED,
	    GTA4L_EMMC_CMD3_TIMELINE_SCHEDULES, 0xFFFFu, 0xFFFFu,
	    0xFFFFFFFFu, 0xFFFFFFFFFFFFFFFFull);
	check(host.cmd3_timeline_count ==
	    GTA4L_EMMC_CMD3_TIMELINE_SCHEDULES,
	    "the store advanced past its scheduled capacity");
	check(host.cmd3_timeline_overflow == 1u,
	    "the store did not count the first capacity overflow");
	check(host.cmd3_timeline[
	    GTA4L_EMMC_CMD3_TIMELINE_SCHEDULES - 1u].iteration ==
	    GTA4L_EMMC_CMD3_TIMELINE_SCHEDULES - 1u,
	    "the store overwrote the last scheduled entry");
	check(host.cmd3_timeline[
	    GTA4L_EMMC_CMD3_TIMELINE_ENTRIES - 1u].kind ==
	    GTA4L_EMMC_CMD3_TRACE_NONE,
	    "a scheduled overflow wrote the reserved terminal slot");
	gta4l_emmc_cmd3_timeline_store_test(&host,
	    GTA4L_EMMC_CMD3_TRACE_TERM_TIMEOUT, 100000u, 1u, 0u, 0x900u,
	    100000u);
	check(host.cmd3_timeline_count ==
	    GTA4L_EMMC_CMD3_TIMELINE_SCHEDULES,
	    "the terminal store changed the scheduled count");
	check(host.cmd3_timeline[
	    GTA4L_EMMC_CMD3_TIMELINE_ENTRIES - 1u].kind ==
	    GTA4L_EMMC_CMD3_TRACE_TERM_TIMEOUT,
	    "the terminal store did not use the reserved slot");
	check(host.cmd3_timeline[
	    GTA4L_EMMC_CMD3_TIMELINE_ENTRIES - 1u].valid == 1u,
	    "the terminal store did not mark its slot valid");
	gta4l_emmc_cmd3_timeline_store_test(&host,
	    GTA4L_EMMC_CMD3_TRACE_SCHEDULED, 100001u, 0u, 0u, 0u, 100001u);
	check(host.cmd3_timeline_overflow == 2u,
	    "the store did not count the second capacity overflow");
	check(host.cmd3_timeline[
	    GTA4L_EMMC_CMD3_TIMELINE_ENTRIES - 1u].kind ==
	    GTA4L_EMMC_CMD3_TRACE_TERM_TIMEOUT,
	    "a later scheduled store overwrote the terminal slot");
}

static void
prepare_hs_width(struct sim *sim, struct gta4l_emmc_host *host, uint32_t bits,
    uint8_t *baseline)
{
	struct gta4l_emmc_hs_result hs;
	struct gta4l_emmc_bus_result bus;
	int rc;

	(void)sim;
	rc = gta4l_emmc_read_ext_csd(host, baseline);
	check(rc == GTA4L_EMMC_OK, "recover setup baseline read failed");
	rc = gta4l_emmc_set_hs_timing(host, 1u, &hs);
	check(rc == GTA4L_EMMC_OK, "recover setup HS entry failed");
	rc = gta4l_emmc_set_bus_width_verified(host, bits, &bus);
	check(rc == GTA4L_EMMC_OK, "recover setup width switch failed");
}

static void
sim_adma_build(uint8_t *table, uint32_t destination, uint32_t blocks,
    uint32_t entry_bytes, uint32_t entries)
{
	uint32_t index;
	uint32_t remaining = blocks * GTA4L_EMMC_BLOCK_BYTES;
	uint32_t length;

	memset(table, 0, 4096);
	for (index = 0; index < entries; index++) {
		length = (remaining > entry_bytes) ? entry_bytes : remaining;
		table[index * 8u + 0u] = (uint8_t)(SIM_ADMA_DESC_VALID |
		    SIM_ADMA_DESC_ACT_TRAN |
		    ((index + 1u == entries) ? SIM_ADMA_DESC_END : 0u));
		table[index * 8u + 1u] = 0u;
		table[index * 8u + 2u] = (uint8_t)(length & 0xFFu);
		table[index * 8u + 3u] = (uint8_t)(length >> 8);
		table[index * 8u + 4u] = (uint8_t)(destination & 0xFFu);
		table[index * 8u + 5u] = (uint8_t)((destination >> 8) & 0xFFu);
		table[index * 8u + 6u] = (uint8_t)((destination >> 16) & 0xFFu);
		table[index * 8u + 7u] = (uint8_t)((destination >> 24) & 0xFFu);
		destination += length;
		remaining -= length;
	}
}

static void
check_adma_blocks(const uint8_t *buffer, uint32_t start, uint32_t count,
    const char *label)
{
	uint32_t block;
	uint32_t index;

	for (block = 0; block < count; block++) {
		for (index = 0; index < GTA4L_EMMC_BLOCK_BYTES; index++) {
			if (buffer[block * GTA4L_EMMC_BLOCK_BYTES + index] !=
			    sim_block_byte(start + block, index)) {
				printf("FAIL %s block %u byte %u\n", label,
				    block, index);
				failures++;
				return;
			}
		}
	}
}

/* One 64-block ADMA2 read for the gta4l-emmc-irq scenarios. */
static int
adma_irq_read(struct sim *sim, struct gta4l_emmc_host *host, uint8_t *table,
    uint8_t *destination, uint32_t destination_bytes,
    struct gta4l_emmc_adma_result *adma)
{
	sim_dma_region_count = 0;
	memset(destination, 0xA5, destination_bytes);
	sim_adma_build(table, 0x00200000u, 64u, 16384u, 2u);
	sim_dma_register(0x00100000u, table, 4096u);
	sim_dma_register(0x00200000u, destination, destination_bytes);
	(void)sim;
	return gta4l_emmc_read_multi_adma(host, 2u, 64u, 0x00100000u, 16u,
	    adma);
}

/* gta4l-emmc-irq=1 data loops against the level-interrupt model. Every
 * case must leave both signal enables masked and must reach the same
 * verdict the polled loop reaches for the same controller behaviour. */
static void
adma_irq_scenario(struct sim *sim, struct gta4l_emmc_host *host,
    const char *scenario, uint8_t *table, uint8_t *destination,
    uint32_t destination_bytes, uint8_t *source)
{
	struct gta4l_emmc_adma_result adma;
	uint64_t start;
	uint64_t waits;
	uint32_t pass;
	uint32_t byte;
	uint32_t index;
	int result;
	int off_logged = 0;

	host->irq_enabled = 1;
	sim->irq_mode = SIM_IRQ_WORKING;
	if (scenario_is(scenario, "adma-irq-off")) {
		host->irq_enabled = 0;
	} else if (scenario_is(scenario, "adma-irq-lost")) {
		sim->irq_mode = SIM_IRQ_LOST;
	} else if (scenario_is(scenario, "adma-irq-refused")) {
		sim->irq_mode = SIM_IRQ_REFUSED;
	} else if (scenario_is(scenario, "adma-irq-early")) {
		sim->irq_mode = SIM_IRQ_EARLY;
	}
	start = sim->time_us;
	if (scenario_is(scenario, "adma-irq-off")) {
		/* The default: a working line is present, but without
		 * gta4l-emmc-irq=1 the loop polls in 10 us steps exactly as
		 * before and never arms or consults the interrupt. */
		sim->adma_tc_delay_us = 2500u;
		result = adma_irq_read(sim, host, table, destination,
		    destination_bytes, &adma);
		check(result == GTA4L_EMMC_OK, "polled ADMA read failed");
		check_adma_blocks(destination, 2u, 64u, "polled ADMA read");
		check(sim->irq_begin_calls == 0u &&
		    sim->irq_wait_calls == 0u && sim->irq_fired == 0u,
		    "gta4l-emmc-irq absent but the hooks were consulted");
		check(host->irq_waits == 0u && host->irq_polled == 0u,
		    "gta4l-emmc-irq absent but the counters moved");
		check(sim->time_us - start >= 2500u &&
		    sim->time_us - start < 2500u + 100u,
		    "polled ADMA read did not finish at TC");
	} else if (scenario_is(scenario, "adma-irq-success") ||
	    scenario_is(scenario, "adma-irq-early")) {
		sim->adma_tc_delay_us = 2500u;
		result = adma_irq_read(sim, host, table, destination,
		    destination_bytes, &adma);
		check(result == GTA4L_EMMC_OK, "IRQ ADMA read failed");
		check_adma_blocks(destination, 2u, 64u, "IRQ ADMA read");
		check(adma.completed_blocks == 64u,
		    "IRQ ADMA completed block count mismatch");
		check(sim->mb_stop_count == 1,
		    "IRQ ADMA read did not issue one CMD12");
		check(sim->irq_fired == 1u,
		    "IRQ ADMA read did not take exactly one interrupt");
		check(host->irq_wakes >= 1u,
		    "IRQ ADMA read never woke on the interrupt");
		check(host->irq_lost == 0u && host->irq_enabled == 1u,
		    "IRQ ADMA read reported a lost interrupt");
		check(sim->time_us - start < 2500u + 200u,
		    "IRQ ADMA read did not end at the interrupt");
		if (scenario_is(scenario, "adma-irq-early")) {
			check(sim->irq_early != 0u,
			    "early-sequence model did not run");
		} else {
			check(host->irq_timeouts == 2u &&
			    host->irq_waits == 3u,
			    "IRQ ADMA read slice accounting mismatch");
		}
	} else if (scenario_is(scenario, "adma-irq-error")) {
		sim->adma_irq_error_delay_us = 1500u;
		result = adma_irq_read(sim, host, table, destination,
		    destination_bytes, &adma);
		check(result == GTA4L_EMMC_ERR_DATA_CRC,
		    "IRQ ADMA data CRC was not reported");
		check(adma.completed_blocks == 0u,
		    "IRQ ADMA CRC failure claimed completed blocks");
		check(adma.reset_data_result == GTA4L_EMMC_OK,
		    "IRQ ADMA CRC failure did not reset the data circuit");
		check(sim->irq_fired >= 1u,
		    "IRQ ADMA error did not interrupt");
		check(sim->time_us - start < 1500u + 50000u,
		    "IRQ ADMA error did not end at the interrupt");
	} else if (scenario_is(scenario, "adma-irq-no-tc")) {
		sim->adma_no_tc = 1;
		result = adma_irq_read(sim, host, table, destination,
		    destination_bytes, &adma);
		check(result == GTA4L_EMMC_ERR_DATA_TIMEOUT,
		    "IRQ ADMA missing TC did not time out");
		check(adma.reset_data_result == GTA4L_EMMC_OK,
		    "IRQ ADMA timeout did not reset the data circuit");
		check(sim->time_us - start >= GTA4L_EMMC_DATA_TIMEOUT_US,
		    "IRQ ADMA timeout ended before the data bound");
		check(sim->time_us - start <
		    GTA4L_EMMC_DATA_TIMEOUT_US + 2u * GTA4L_EMMC_IRQ_SLICE_US +
		    100000u, "IRQ ADMA timeout overran the data bound");
		check(host->irq_waits >= 990u && host->irq_waits <= 1001u,
		    "IRQ ADMA timeout slice count out of bounds");
		check(host->irq_lost == 0u,
		    "IRQ ADMA timeout reported a lost interrupt");
	} else if (scenario_is(scenario, "adma-irq-lost")) {
		/* No interrupt ever arrives: every transfer still completes
		 * one slice late, and the limit turns the path off. */
		sim->adma_tc_delay_us = 300u;
		for (pass = 0; pass < GTA4L_EMMC_IRQ_LOST_LIMIT + 1u;
		    pass++) {
			waits = host->irq_waits;
			sim->mb_stop_count = 0;
			result = adma_irq_read(sim, host, table, destination,
			    destination_bytes, &adma);
			check(result == GTA4L_EMMC_OK,
			    "lost-interrupt ADMA read failed");
			check_adma_blocks(destination, 2u, 64u,
			    "lost-interrupt ADMA read");
			if (pass == GTA4L_EMMC_IRQ_LOST_LIMIT) {
				check(host->irq_waits == waits,
				    "disabled interrupt path still waited");
			}
		}
		check(sim->irq_fired == 0u, "lost model fired");
		check(host->irq_lost == GTA4L_EMMC_IRQ_LOST_LIMIT,
		    "lost interrupt count mismatch");
		check(host->irq_enabled == 0u,
		    "lost-interrupt limit did not disable the path");
		for (index = 0; index < sim->log_count; index++) {
			if (sim->log_event[index] == GTA4L_EMMC_LOG_IRQ_OFF) {
				off_logged = 1;
			}
		}
		check(off_logged != 0, "interrupt disable was not logged");
	} else if (scenario_is(scenario, "adma-irq-refused")) {
		sim->adma_tc_delay_us = 300u;
		result = adma_irq_read(sim, host, table, destination,
		    destination_bytes, &adma);
		check(result == GTA4L_EMMC_OK,
		    "refused-sleep ADMA read failed");
		check_adma_blocks(destination, 2u, 64u,
		    "refused-sleep ADMA read");
		check(sim->irq_wait_calls == 0u && host->irq_waits == 0u,
		    "refused-sleep ADMA read slept");
		check(host->irq_polled >= 25u,
		    "refused-sleep ADMA read did not poll");
		check(host->irq_enabled == 1u,
		    "refused sleep disabled the interrupt path");
	} else if (scenario_is(scenario, "adma-write-irq-success")) {
		memset(source, 0x3C, 8u * GTA4L_EMMC_BLOCK_BYTES);
		sim_dma_region_count = 0;
		sim_adma_build(table, 0x00200000u, 8u, 4096u, 1u);
		sim_dma_register(0x00100000u, table, 4096u);
		sim_dma_register(0x00200000u, source,
		    8u * GTA4L_EMMC_BLOCK_BYTES);
		sim->adma_tc_delay_us = 2500u;
		result = gta4l_emmc_write_blocks_adma(host, 2u, 8u,
		    0x00100000u, 8u, &adma);
		check(result == GTA4L_EMMC_OK, "IRQ ADMA write failed");
		check(adma.completed_blocks == 8u,
		    "IRQ ADMA write completed block count mismatch");
		check(sim->cmd25_count == 1,
		    "IRQ ADMA write did not issue one CMD25");
		for (byte = 0; byte < 8u * GTA4L_EMMC_BLOCK_BYTES; byte++) {
			if (sim->write_multi[byte] != source[byte]) {
				break;
			}
		}
		check(byte == 8u * GTA4L_EMMC_BLOCK_BYTES,
		    "IRQ ADMA write data does not match the source");
		check(sim->irq_fired == 1u,
		    "IRQ ADMA write did not take exactly one interrupt");
		check(host->irq_lost == 0u,
		    "IRQ ADMA write reported a lost interrupt");
	}
	check(sim->irq_bad_arm == 0u,
	    "interrupt wait armed the wrong signal enables");
	check(sim->irq_cc_rearmed == 0u,
	    "latched CC was re-armed (level storm)");
	check(sim->normal_signal == 0u && sim->error_signal == 0u,
	    "interrupt signalling left enabled after the transfer");
	check((sim_read8(sim, GTA4L_EMMC_SPACE_SDHCI,
	    GTA4L_EMMC_REG_HOST_CONTROL) & SIM_HOST_DMA_MASK) == 0u,
	    "IRQ ADMA select was not cleared on exit");
}

/* Direct DAT0 model checks: idle passes on the first sample, a busy card is
 * released after the programmed number of reads, and a stuck card consumes
 * the full command timeout and reports CARD_NOT_READY. */
static void
busy_release_scenario(struct sim *sim, struct gta4l_emmc_host *host,
    const char *scenario)
{
	uint64_t start = sim->time_us;
	int result;

	if (scenario_is(scenario, "busy-release-polls")) {
		sim->dat0_busy_reads = 3;
	} else if (scenario_is(scenario, "busy-release-stuck")) {
		sim->dat0_never_release = 1;
	}

	result = gta4l_emmc_wait_busy_release_test(host);

	if (scenario_is(scenario, "busy-release-idle")) {
		check(result == GTA4L_EMMC_OK,
		    "idle card was not released");
		check(sim->time_us == start,
		    "idle card consumed a poll delay");
	} else if (scenario_is(scenario, "busy-release-polls")) {
		check(result == GTA4L_EMMC_OK,
		    "busy card was not released after the modeled polls");
		check(sim->dat0_busy_reads == 0,
		    "the modeled busy reads were not consumed");
		check(sim->time_us == start + 3u * GTA4L_EMMC_POLL_STEP_US,
		    "the busy release did not poll the modeled interval");
	} else {
		check(result == GTA4L_EMMC_ERR_CARD_NOT_READY,
		    "stuck DAT0 was not reported at the bound");
		check(sim->time_us == start +
		    (uint64_t)GTA4L_EMMC_CMD_TIMEOUT_US,
		    "stuck DAT0 did not consume the command timeout");
	}
}

int
main(int argc, char **argv)
{
	const char *scenario = (argc > 1) ? argv[1] : "success";
	struct sim sim;
	struct gta4l_emmc_host host;
	uint8_t block0[GTA4L_EMMC_BLOCK_BYTES];
	uint8_t block1[GTA4L_EMMC_BLOCK_BYTES];
	uint8_t block5[GTA4L_EMMC_BLOCK_BYTES];
	uint8_t ext[GTA4L_EMMC_EXT_CSD_BYTES];
	struct gta4l_emmc_bus_result bus;
	struct gta4l_emmc_bus_result recover;
	struct gta4l_emmc_bus_reset_result bus_reset;
	struct gta4l_emmc_post_write_drain_result drain;
	struct gta4l_emmc_hs_result hs;
	struct gta4l_emmc_recover_result both;
	struct gta4l_emmc_adma_result adma;
	static uint8_t mb_blocks[SIM_MB_TEST_BLOCKS * GTA4L_EMMC_BLOCK_BYTES];
	static uint8_t adma_table[4096];
	static uint8_t adma_dest[64u * 1024u];
	static uint8_t adma_src[64u * 1024u];
	int result;
	int expected;

	sim_init(&sim);
	memset(&host, 0, sizeof(host));
	host.ops = &sim_ops;
	host.context = &sim;
	host.counter_hz = 1000000u;
	host.fixed_1v8 = 1;
	host.pad_pwr_switch = 1;

	if (scenario_is(scenario, "busy-release-idle") ||
	    scenario_is(scenario, "busy-release-polls") ||
	    scenario_is(scenario, "busy-release-stuck")) {
		busy_release_scenario(&sim, &host, scenario);
		if (failures != 0) {
			return 1;
		}
		printf("PASS %s\n", scenario);
		return 0;
	}

	if (strcmp(scenario, "cmd3-timeline-store-boundary") == 0) {
		timeline_store_boundary();
		if (failures != 0) {
			return 1;
		}
		printf("PASS %s\n", scenario);
		return 0;
	}

	if (scenario_is(scenario, "reset-timeout")) {
		sim.reset_timeout = 1;
	} else if (scenario_is(scenario, "clock-timeout")) {
		sim.clock_timeout = 1;
	} else if (scenario_is(scenario, "clock-branch-apps-fail")) {
		sim.apps_branch_fail = 1;
	} else if (scenario_is(scenario, "clock-branch-ahb-fail")) {
		sim.ahb_branch_fail = 1;
	} else if (scenario_is(scenario, "power-off")) {
		sim.power_off = 1;
	} else if (scenario_is(scenario, "power-no-request")) {
		sim.power_no_request = 1;
	} else if (scenario_is(scenario, "power-stuck")) {
		sim.power_stuck = 1;
	} else if (scenario_is(scenario, "power-io-only")) {
		sim.power_io_only = 1;
	} else if (scenario_is(scenario, "power-delayed-bus")) {
		sim.power_delayed_bus = 1;
	} else if (scenario_is(scenario, "power-bus-then-io")) {
		sim.power_io_delayed = 1;
	} else if (scenario_is(scenario, "power-wrong-io")) {
		sim.power_wrong_io = 1;
	} else if (scenario_is(scenario, "power-wrong-io-then-correct")) {
		sim.power_io_wrong_then_correct = 1;
	} else if (scenario_is(scenario, "power-late-bus-only")) {
		sim.power_late_bus_only = 1;
	} else if (scenario_is(scenario, "power-io-then-wrong")) {
		sim.power_io_then_wrong = 1;
	} else if (scenario_is(scenario, "power-opposite-io")) {
		sim.power_opposite_io = 1;
	} else if (scenario_is(scenario, "power-unchanged-1v8-bus-only")) {
		/* Model a controller that preserved VDD_180 across reset: the
		 * write changes nothing, so no IO request is due, but a
		 * standalone BUS_ON then implies the wrong level. */
		sim.preserve_host_control2 = 1;
		sim.sdhci[GTA4L_EMMC_REG_HOST_CONTROL2] =
		    (uint8_t)(SIM_CTRL_VDD_180 & 0xFFu);
		sim.sdhci[GTA4L_EMMC_REG_HOST_CONTROL2 + 1u] = 0;
	} else if (scenario_is(scenario, "power-wrong-io-on-ack")) {
		sim.power_io_on_ack = 1;
	} else if (scenario_is(scenario, "power-churn")) {
		sim.power_churn = 1;
	} else if (scenario_is(scenario, "data-sector-4k")) {
		sim.data_sector_4k = 1;
		sim_fill_ext_csd(&sim);
	} else if (scenario_is(scenario, "data-sector-reserved")) {
		/* A reserved DATA_SECTOR_SIZE encoding must not be treated
		 * as the 512-byte default. */
		sim.data_sector_size_code = 2;
		sim_fill_ext_csd(&sim);
	} else if (scenario_is(scenario, "rcg-busy")) {
		sim.rcg_busy = 1;
	} else if (scenario_is(scenario, "cmd-timeout")) {
		sim.cmd_timeout = 1;
	} else if (scenario_is(scenario, "cmd-crc")) {
		sim.cmd_crc_index = GTA4L_EMMC_CMD2;
	} else if (scenario_is(scenario, "cmd-crc-with-cc")) {
		/* A controller may report command complete together with the
		 * CRC error. The error must win and must not be masked. */
		sim.cmd_crc_index = GTA4L_EMMC_CMD2;
		sim.cmd_crc_with_cc = 1;
	} else if (scenario_is(scenario, "cmd-crc-snapshot")) {
		/* Clearing the error latch also invalidates RESPONSE0..3.
		 * The failure record must already hold the raw words. */
		sim.cmd_crc_index = GTA4L_EMMC_CMD2;
		sim.clear_response_on_w1c = 1;
	} else if (scenario_is(scenario, "warm-from-held")) {
		/* The previous boot left the card in HS/8-bit. CMD0 must
		 * return the volatile bus mode to the reset selection before
		 * the new identification runs. */
		sim.ext_csd[SIM_BUS_WIDTH_OFF] = 2;
		sim.ext_csd[SIM_HS_TIMING_OFF] = 1;
		sim.sdhci[GTA4L_EMMC_REG_HOST_CONTROL] =
		    (uint8_t)SIM_HOST_CONTROL_8BIT;
	} else if (scenario_is(scenario, "cmd0-crc")) {
		sim.cmd_crc_index = GTA4L_EMMC_CMD0;
	} else if (scenario_is(scenario, "cmd1-crc")) {
		sim.cmd_crc_index = GTA4L_EMMC_CMD1;
	} else if (scenario_is(scenario, "cmd1-timeout-recovery-crc")) {
		/* The first CMD1 attempt times out while the card is busy;
		 * the retry succeeds, then CMD2 fails its CRC check. */
		sim.cmd1_timeouts_remaining = 1;
		sim.cmd_crc_index = GTA4L_EMMC_CMD2;
	} else if (scenario_is(scenario, "cmd1-not-ready-then-ready")) {
		/* Two completed but not-ready CMD1 replies, then a ready
		 * reply: three attempts, no timeouts, matching the
		 * 2026-10-31 hardware counters. */
		sim.cmd1_not_ready_remaining = 2;
	} else if (scenario_is(scenario, "cmd1-not-ready-then-ready-crc")) {
		/* The recorded hardware sequence: two not-ready CMD1 replies,
		 * a ready CMD1, then a CMD2 CRC failure. */
		sim.cmd1_not_ready_remaining = 2;
		sim.cmd_crc_index = GTA4L_EMMC_CMD2;
	} else if (scenario_is(scenario, "cmd1-crc-retire")) {
		/* Hypothetical controller model: the internal CRC source
		 * needs the full 8 us after the ready CMD1. The candidate
		 * delay must make this run pass. */
		sim.cmd1_crc_retire_us = (int)GTA4L_EMMC_CMD1_CRC_RETIRE_US;
	} else if (scenario_is(scenario, "cmd1-crc-retire-not-ready")) {
		/* Same model after two not-ready replies: only the final
		 * ready attempt must be followed by the 8 us delay. */
		sim.cmd1_not_ready_remaining = 2;
		sim.cmd1_crc_retire_us = (int)GTA4L_EMMC_CMD1_CRC_RETIRE_US;
	} else if (scenario_is(scenario, "cmd1-crc-retire-short")) {
		/* Negative control: the model needs one microsecond more
		 * than the candidate delay, so CMD2 must fail CMD_CRC. */
		sim.cmd1_crc_retire_us =
		    (int)(GTA4L_EMMC_CMD1_CRC_RETIRE_US + 1u);
	} else if (scenario_is(scenario, "cmd1-clear-invalidates-window")) {
		/* A controller may drop RESPONSE0..3 when the normal-status
		 * latch is cleared. The CMD1 window must already be captured;
		 * the pre-CMD2 window then reflects the cleared registers. */
		sim.clear_response_on_normal_w1c = 1;
	} else if (scenario_is(scenario, "cmd2-crc-distinct")) {
		/* Distinct post-CMD1 and failed-CMD2 windows. Seed stale
		 * words beyond RESPONSE0 so every captured word is checked. */
		sim_write32(&sim, GTA4L_EMMC_SPACE_SDHCI,
		    GTA4L_EMMC_REG_RESPONSE + 4u, 0x01020304u);
		sim_write32(&sim, GTA4L_EMMC_SPACE_SDHCI,
		    GTA4L_EMMC_REG_RESPONSE + 8u, 0x05060708u);
		sim_write32(&sim, GTA4L_EMMC_SPACE_SDHCI,
		    GTA4L_EMMC_REG_RESPONSE + 12u, 0x090A0B0Cu);
		sim.cmd_crc_index = GTA4L_EMMC_CMD2;
	} else if (scenario_is(scenario, "cmd2-crc-unchanged")) {
		/* CMD2 fails without updating the response registers: the
		 * pre-CMD2 and failed windows are identical. */
		sim.cmd_crc_index = GTA4L_EMMC_CMD2;
		sim.cmd2_keep_response = 1;
	} else if (scenario_is(scenario, "cmd2-crc-ocr-like")) {
		/* CMD2 fails after loading the hardware's OCR-like raw
		 * window (origin unconfirmed). */
		sim.cmd_crc_index = GTA4L_EMMC_CMD2;
		sim.cmd2_ocr_like_response = 1;
	} else if (scenario_is(scenario, "cmd1-timeout-recover")) {
		/* A single busy timeout is recovered by the retry; the run must
		 * finish with no failure record at all. */
		sim.cmd1_timeouts_remaining = 1;
	} else if (scenario_is(scenario, "cmd1-timeout-exhausted")) {
		/* Every CMD1 attempt times out: the final timeout must stay
		 * recorded instead of being retired with the earlier ones. */
		sim.cmd1_timeouts_remaining = 1000;
	} else if (scenario_is(scenario, "cmd-index")) {
		sim.cmd_index = 1;
	} else if (scenario_is(scenario, "vendor-mclk-hs400")) {
		uint32_t vendor = sim_read32(&sim, GTA4L_EMMC_SPACE_SDHCI,
		    GTA4L_EMMC_REG_CORE_VENDOR_SPEC);

		vendor = (vendor & ~SIM_VENDOR_MCLK_SEL_MASK) |
		    SIM_VENDOR_MCLK_SEL_HS400;
		sim_write32(&sim, GTA4L_EMMC_SPACE_SDHCI,
		    GTA4L_EMMC_REG_CORE_VENDOR_SPEC, vendor);
	} else if (scenario_is(scenario, "vendor-hc-select-en")) {
		uint32_t vendor = sim_read32(&sim, GTA4L_EMMC_SPACE_SDHCI,
		    GTA4L_EMMC_REG_CORE_VENDOR_SPEC);

		vendor |= SIM_VENDOR_HC_SELECT_IN_EN |
		    SIM_VENDOR_HC_SELECT_IN_MASK | SIM_VENDOR_CLK_PWRSAVE;
		sim_write32(&sim, GTA4L_EMMC_SPACE_SDHCI,
		    GTA4L_EMMC_REG_CORE_VENDOR_SPEC, vendor);
	} else if (scenario_is(scenario, "data-timeout-init")) {
		sim.data_timeout = 1;
	} else if (scenario_is(scenario, "data-crc-init")) {
		sim.data_crc = 1;
	} else if (scenario_is(scenario, "no-tc-init")) {
		sim.no_tc = 1;
	} else if (scenario_is(scenario, "no-brr-init")) {
		sim.no_brr = 1;
	} else if (scenario_is(scenario, "card-not-ready")) {
		sim.card_never_ready = 1;
	} else if (scenario_is(scenario, "bad-cid")) {
		sim.bad_cid = 1;
	} else if (scenario_is(scenario, "bad-csd")) {
		sim.bad_csd = 1;
	} else if (scenario_is(scenario, "cmd3-error")) {
		sim.cmd3_error = 1;
	} else if (scenario_is(scenario, "cmd2-normalized")) {
		/* Model the cmd2window observation: the controller stores the
		 * CID words in normalized order with the CRC trailer in the
		 * low byte of RESPONSE3. The raw capture must preserve that
		 * layout while the decoded CID is kept separate. */
		sim.cmd2_normalized_layout = 1;
	} else if (scenario_is(scenario, "cmd3-no-cc")) {
		/* CMD3 loads its R1 response but never raises CC. */
		sim.cmd3_no_cc = 1;
	} else if (scenario_is(scenario, "cmd3-late-cc")) {
		/* CC appears only after the final in-loop normal-status
		 * sample, i.e. in the fresh post-timeout read. */
		sim.cmd3_late_cc = 1;
	} else if (scenario_is(scenario, "cmd3-stale-cc")) {
		/* A stale CC survives the pre-CMD3 status clear. */
		sim.cmd3_stale_cc = 1;
	} else if (scenario_is(scenario, "cmd3-identify")) {
		/* CMD3 returns the Identify-state R1 status seen on
		 * hardware. */
		sim.cmd3_identify_status = 1;
	} else if (scenario_is(scenario, "cmd3-retry-clean")) {
		host.cmd3_retry_enabled = 1;
	} else if (scenario_is(scenario, "cmd3-retry-pass")) {
		host.cmd3_retry_enabled = 1;
		sim.cmd3_timeouts_remaining = 1;
	} else if (scenario_is(scenario, "cmd3-retry-fail")) {
		host.cmd3_retry_enabled = 1;
		sim.cmd3_timeouts_remaining = 2;
	} else if (scenario_is(scenario, "cmd3-retry-status")) {
		host.cmd3_retry_enabled = 1;
		sim.cmd3_timeouts_remaining = 1;
		sim.cmd3_r1_error_after = 2;
	} else if (scenario_is(scenario, "cmd3-retry-later-fail")) {
		host.cmd3_retry_enabled = 1;
		sim.cmd3_timeouts_remaining = 1;
		sim.cmd_late_error_index = GTA4L_EMMC_CMD9;
	} else if (scenario_is(scenario, "cmd3-enable-readback")) {
		/* The status-enable readback does not reflect the value the
		 * core programmed, without changing the actual enables. */
		sim.enable_readback_wrong = 1;
	} else if (scenario_is(scenario, "cmd7-tc-only")) {
		/* Owner-transcribed failure: TC is set, CC is absent, and the
		 * retained response window looks like the CMD9 CSD tail. */
		sim.cmd7_cc_immediate = 0;
		sim.cmd7_tc_immediate = 1;
		sim.cmd7_keep_response = 1;
	} else if (scenario_is(scenario, "cmd7-fresh-window")) {
		/* Same TC-only timeout, but the response window changes at
		 * CMD7 submission. Equality of the pre and terminal windows
		 * is not required for, and does not prove, staleness. */
		sim.cmd7_cc_immediate = 0;
		sim.cmd7_tc_immediate = 1;
		sim.cmd7_fresh_response = 1;
		sim.cmd7_window[0] = 0x40400CF6u;
		sim.cmd7_window[1] = 0xDBFFEF0Fu;
		sim.cmd7_window[2] = 0x5903FF00u;
		sim.cmd7_window[3] = 0x00070000u;
	} else if (scenario_is(scenario, "cmd7-cc-then-tc")) {
		/* CC first; the busy release arrives 50 us later. Success
		 * requires both events; CC stays sticky over repeated polls. */
		sim.cmd7_cc_immediate = 1;
		sim.cmd7_tc_immediate = 0;
		sim.cmd7_tc_delay = 50;
	} else if (scenario_is(scenario, "cmd7-tc-then-cc")) {
		/* TC is visible first; CC appears on the second poll sample. */
		sim.cmd7_cc_immediate = 0;
		sim.cmd7_cc_delay = 10;
		sim.cmd7_tc_immediate = 1;
	} else if (scenario_is(scenario, "cmd7-simultaneous")) {
		/* Zero-length busy interval: CC and TC on the first sample. */
		sim.cmd7_cc_immediate = 1;
		sim.cmd7_tc_immediate = 1;
	} else if (scenario_is(scenario, "cmd7-terminal-change")) {
		/* The ignored status bit changes after the final poll sample
		 * so a reused poll sample is distinguishable from a fresh
		 * terminal sample. */
		sim.cmd7_cc_immediate = 1;
		sim.cmd7_tc_immediate = 1;
		sim.cmd7_script = 1;
		sim.cmd7_script_values = cmd7_terminal_change_script;
		sim.cmd7_script_length =
		    (uint32_t)(sizeof(cmd7_terminal_change_script) /
		    sizeof(cmd7_terminal_change_script[0]));
	} else if (scenario_is(scenario, "cmd7-last-poll")) {
		/* Both events become due on the last permitted poll. */
		sim.cmd7_cc_immediate = 0;
		sim.cmd7_cc_delay = (int)(GTA4L_EMMC_CMD_TIMEOUT_US -
		    GTA4L_EMMC_POLL_STEP_US);
		sim.cmd7_tc_immediate = 0;
		sim.cmd7_tc_delay = (int)(GTA4L_EMMC_CMD_TIMEOUT_US -
		    GTA4L_EMMC_POLL_STEP_US);
	} else if (scenario_is(scenario, "cmd7-delayed-release")) {
		/* A 200 us busy interval must block the next command. */
		sim.cmd7_cc_immediate = 1;
		sim.cmd7_tc_immediate = 0;
		sim.cmd7_tc_delay = 200;
	} else if (scenario_is(scenario, "cmd7-dat0-late-release")) {
		/* CMD7 completes in budget (CC+TC), but the card keeps DAT0
		 * low just past the busy helper's 1 s bound. The tolerant wait
		 * must fall through and let the CMD13 poll finish init. */
		sim.cmd7_cc_immediate = 1;
		sim.cmd7_tc_immediate = 1;
		sim.dat0_cmd7_busy_valid = 1;
	} else if (scenario_is(scenario, "cmd7-late-tc")) {
		/* TC first becomes due after the full in-budget window. */
		sim.cmd7_cc_immediate = 1;
		sim.cmd7_tc_immediate = 0;
		sim.cmd7_tc_delay = (int)GTA4L_EMMC_CMD_TIMEOUT_US;
	} else if (scenario_is(scenario, "cmd7-cc-only")) {
		/* CC is accepted but the busy release never arrives. */
		sim.cmd7_cc_immediate = 1;
		sim.cmd7_tc_immediate = 0;
	} else if (scenario_is(scenario, "cmd7-neither")) {
		/* Neither completion ever arrives. */
		sim.cmd7_cc_immediate = 0;
		sim.cmd7_tc_immediate = 0;
	} else if (scenario_is(scenario, "cmd7-stale-status")) {
		/* Stale CC/TC/error latched after the CMD9 tail clear must be
		 * removed by the CMD7 pre-command clear. */
		sim.cmd7_stale_status = 1;
	} else if (scenario_is(scenario, "cmd7-busy-error")) {
		/* Error latched together with both completions: error
		 * precedence must win. */
		sim.cmd7_cc_immediate = 1;
		sim.cmd7_tc_immediate = 1;
		sim.cmd7_error_delay = 0;
		sim.cmd7_error_status = GTA4L_EMMC_INT_ERR_CMD_TIMEOUT;
	} else if (scenario_is(scenario, "cmd7-late-error")) {
		/* Both completions arrive first; the error becomes due during
		 * the explicit response-read latency and is evaluated in the
		 * terminal sample. */
		sim.cmd7_cc_immediate = 1;
		sim.cmd7_tc_immediate = 1;
		sim.cmd7_access_latency_us = 1;
		sim.cmd7_error_delay = 1;
		sim.cmd7_error_status = GTA4L_EMMC_INT_ERR_CMD_TIMEOUT;
	} else if (scenario_is(scenario, "cmd7-terminal-error")) {
		/* Both completions arrive first. The error is not due at the
		 * first terminal error sample; it becomes due during the
		 * terminal command/argument/response reads and must be caught
		 * by the final error sample before the status clear. */
		sim.cmd7_cc_immediate = 1;
		sim.cmd7_tc_immediate = 1;
		sim.cmd7_access_latency_us = 1;
		sim.cmd7_error_delay = 2;
		sim.cmd7_error_status = GTA4L_EMMC_INT_ERR_CMD_TIMEOUT;
	} else if (scenario_is(scenario, "cmd7-data-timeout-after-cc")) {
		/* DATA_TIMEOUT after CC and before TC maps to a failure. */
		sim.cmd7_cc_immediate = 1;
		sim.cmd7_tc_immediate = 0;
		sim.cmd7_tc_delay = 100;
		sim.cmd7_error_delay = 50;
		sim.cmd7_error_status = GTA4L_EMMC_INT_ERR_DATA_TIMEOUT;
	} else if (scenario_is(scenario, "cmd7-data-crc-after-cc")) {
		/* DATA_CRC after CC and before TC maps to a failure. */
		sim.cmd7_cc_immediate = 1;
		sim.cmd7_tc_immediate = 0;
		sim.cmd7_tc_delay = 100;
		sim.cmd7_error_delay = 50;
		sim.cmd7_error_status = GTA4L_EMMC_INT_ERR_DATA_CRC;
	} else if (scenario_is(scenario, "cmd0-irrelevant-tc") ||
	    scenario_is(scenario, "cmd2-irrelevant-tc") ||
	    scenario_is(scenario, "cmd3-irrelevant-tc")) {
		/* A non-busy response type must not treat TC as completion. */
		sim.irrelevant_tc_valid = 1;
		sim.irrelevant_tc_index =
		    scenario_is(scenario, "cmd0-irrelevant-tc") ?
		    GTA4L_EMMC_CMD0 :
		    (scenario_is(scenario, "cmd2-irrelevant-tc") ?
		    GTA4L_EMMC_CMD2 : GTA4L_EMMC_CMD3);
	} else if (scenario_is(scenario, "cmd7-trace-overflow")) {
		/* Neither completion appears and an ignored normal-status bit
		 * changes on every sample, so the bounded trace overflows. */
		sim.cmd7_cc_immediate = 0;
		sim.cmd7_tc_immediate = 0;
		sim.cmd7_toggle_status = 1;
	} else if (scenario_is(scenario, "cmd7-trace-plateau")) {
		/* Alternate past the bounded store, then stop changing. Only
		 * observed changes may advance the overflow counter. */
		sim.cmd7_cc_immediate = 0;
		sim.cmd7_tc_immediate = 0;
		sim.cmd7_script = 1;
		sim.cmd7_script_values = cmd7_trace_plateau_script;
		sim.cmd7_script_length =
		    (uint32_t)(sizeof(cmd7_trace_plateau_script) /
		    sizeof(cmd7_trace_plateau_script[0]));
	} else if (scenario_is(scenario, "cmd7-trace-return")) {
		/* After the store fills, a sample that differs from the
		 * previous observation but equals the last stored entry is
		 * still an observed change, then the sequence plateaus. */
		sim.cmd7_cc_immediate = 0;
		sim.cmd7_tc_immediate = 0;
		sim.cmd7_script = 1;
		sim.cmd7_script_values = cmd7_trace_return_script;
		sim.cmd7_script_length =
		    (uint32_t)(sizeof(cmd7_trace_return_script) /
		    sizeof(cmd7_trace_return_script[0]));
	} else if (scenario_is(scenario, "small-card")) {
		sim.sector_count = 4096u;
		sim_fill_ext_csd(&sim);
	} else if (scenario_is(scenario, "partition-access")) {
		sim.partition_config = 1u;
		sim_fill_ext_csd(&sim);
	} else if (scenario_is(scenario, "cmd9-late-error")) {
		/* CMD9's response is intact, but an error becomes visible
		 * while it is being read. The non-busy path must evaluate the
		 * latch again before the status clear. */
		sim.cmd_late_error_index = GTA4L_EMMC_CMD9;
	} else if (scenario_is(scenario, "signaling-3v3")) {
		host.fixed_1v8 = 0;
		host.pad_pwr_switch = 0;
	} else if (scenario_is(scenario, "pad-switch-off")) {
		host.pad_pwr_switch = 0;
	} else if (scenario_is(scenario, "version")) {
		sim_write32(&sim, GTA4L_EMMC_SPACE_SDHCI,
		    GTA4L_EMMC_REG_MCI_VERSION, 0x20000000u);
	} else if (scenario_is(scenario, "multi-late-error")) {
		/* The error becomes visible during the fourth block's drain,
		 * so four complete blocks are observed before it is sampled. */
		sim.data_late_error_words =
		    (int)((GTA4L_EMMC_BLOCK_BYTES / 4u) * 4u);
	} else if (scenario_is(scenario, "multi-drain-tc")) {
		/* Every sector drains, but completion arrives only inside the
		 * post-bound window. */
		sim.mb_tc_delay_us = (int)GTA4L_EMMC_DATA_TIMEOUT_US + 1000;
	} else if (scenario_is(scenario, "multi-drain-brr")) {
		/* The last sector becomes buffer-read ready only inside the
		 * post-bound window; completion follows its drain. */
		sim.mb_last_brr_delay_us =
		    (int)GTA4L_EMMC_DATA_TIMEOUT_US + 1000;
	} else if (scenario_is(scenario, "multi-drain-error")) {
		/* Completion never arrives and a data CRC error becomes
		 * visible inside the post-bound window. */
		sim.mb_no_tc = 1;
		sim.mb_error_delay_us = (int)GTA4L_EMMC_DATA_TIMEOUT_US + 1000;
		sim.mb_error_status = GTA4L_EMMC_INT_ERR_DATA_CRC;
	} else if (scenario_is(scenario, "multi-drain-stall")) {
		/* Attempt-2 replay: every sector drains and completion never
		 * arrives, so the secondary window is exhausted. */
		sim.mb_no_tc = 1;
	} else if (scenario_is(scenario, "multi-stop-tc-only")) {
		sim.mb_no_cc = 1;
	} else if (scenario_is(scenario, "multi-stop-late-cc")) {
		sim.mb_late_cc = 1;
	} else if (scenario_is(scenario, "multi-stop-busy-timeout")) {
		sim.mb_stop_no_tc = 1;
	} else if (scenario_is(scenario, "multi-stop-crc")) {
		sim.cmd_crc_index = GTA4L_EMMC_CMD12;
	} else if (scenario_is(scenario, "multi-stop-late-error")) {
		sim.cmd_late_error_index = GTA4L_EMMC_CMD12;
	} else if (scenario_is(scenario, "multi-deadline-data")) {
		sim.mb_last_brr_delay_us = 50000;
	} else if (scenario_is(scenario, "multi-card-status")) {
		sim.mb_response_error = 1;
	} else if (scenario_is(scenario, "bus-width-cmd6-error")) {
		sim.bus_width_switch_error = 1;
	} else if (scenario_is(scenario, "bus-width-stuck")) {
		sim.bus_width_stuck = 1;
	} else if (scenario_is(scenario, "bus-width-verified-4")) {
		/* The card switch takes effect, but byte 183 remains
		 * unreadable (reads 0), as JEDEC specifies. */
		sim.bus_width_readback_zero = 1;
	} else if (scenario_is(scenario, "bus-width-verified-mismatch")) {
		sim.bus_width_verify_mismatch = 1;
	} else if (scenario_is(scenario, "bus-width-verified-rollback-fail")) {
		sim.bus_width_verify_mismatch = 1;
		sim.bus_width_rollback_fail = 1;
	} else if (scenario_is(scenario,
	    "bus-width-verified-cmd6-error")) {
		sim.bus_width_switch_error = 1;
	} else if (scenario_is(scenario, "bus-width-recover") ||
	    scenario_is(scenario, "bus-width-recover-unproven") ||
	    scenario_is(scenario, "bus-width-recover-mismatch") ||
	    scenario_is(scenario, "bus-width-recover-retry") ||
	    scenario_is(scenario, "bus-width-recover-cmd6-error")) {
		/* The scenario body injects the wedge after the verified
		 * switch, so the setup needs no fault. */
	} else if (scenario_is(scenario, "bus-width-busy")) {
		/* wait_tran allows ten CMD13 attempts; the switch arms a poll
		 * budget beyond that so the bounded wait must expire. */
		sim.bus_width_busy = 1;
	} else if (scenario_is(scenario, "hs-timing-stuck")) {
		sim.hs_timing_stuck = 1;
	} else if (scenario_is(scenario, "hs-timing-cmd6-error")) {
		sim.bus_width_switch_error = 1;
	} else if (scenario_is(scenario, "bus-test-data-timeout")) {
		sim.bus_test_data_timeout = 1;
	} else if (scenario_is(scenario, "bus-test-data-crc")) {
		sim.bus_test_data_crc = 1;
	} else if (scenario_is(scenario, "bus-test-status")) {
		sim.bus_test_status_error = 1;
	} else if (scenario_is(scenario, "bus-test-read-timeout")) {
		sim.bus_test_read_timeout = 1;
	} else if (scenario_is(scenario, "bus-test-read-crc") ||
	    scenario_is(scenario, "bus-test-verified-crc")) {
		sim.bus_test_read_crc = 1;
	} else if (scenario_is(scenario, "bus-test-read-status")) {
		sim.bus_test_read_status = 1;
	} else if (scenario_is(scenario, "bus-test-mismatch-4")) {
		sim.bus_test_corrupt_word = 0;
		sim.bus_test_corrupt_xor = 0x00000001u;
	} else if (scenario_is(scenario, "bus-test-mismatch-8")) {
		/* Corrupt the second pattern byte (0xAA -> 0xAB) so the 8-bit
		 * failure is bound to the exact returned word 0x54AA. */
		sim.bus_test_corrupt_word = 0;
		sim.bus_test_corrupt_xor = 0x00000100u;
	} else if (scenario_is(scenario, "bus-test-mismatch-1")) {
		sim.bus_test_corrupt_word = 0;
		/* Only the first two returned bits are defined for DAT0. */
		sim.bus_test_corrupt_xor = 0x00000080u;
	} else if (scenario_is(scenario, "bus-test-tolerate-timeout") ||
	    scenario_is(scenario, "bus-test-tolerate-inhibit") ||
	    scenario_is(scenario, "bus-test-tolerate-write-crc")) {
		/* The Linux mmc_bus_test() rule: a CMD19 write-phase data
		 * timeout is the expected no-CRC-status class and is tolerated
		 * only when the caller opts in. The reset must clear the data
		 * circuit before CMD14. */
		if (scenario_is(scenario, "bus-test-tolerate-write-crc")) {
			sim.bus_test_data_crc = 1;
		} else {
			sim.bus_test_write_timeout = 1;
			if (scenario_is(scenario,
			    "bus-test-tolerate-inhibit")) {
				sim.bus_test_reset_no_inhibit_clear = 1;
			}
		}
	} else if (scenario_is(scenario, "bus-reset-pass") ||
	    scenario_is(scenario, "bus-reset-mismatch") ||
	    scenario_is(scenario, "bus-reset-read-timeout") ||
	    scenario_is(scenario, "bus-reset-read-crc") ||
	    scenario_is(scenario, "bus-reset-read-status")) {
		/* The recorded rung-1 input: the CMD19 write drains but never
		 * latches TC and leaves DAT_INHIBIT raised until the data
		 * reset. */
		sim.bus_test_write_timeout = 1;
		if (scenario_is(scenario, "bus-reset-mismatch")) {
			sim.bus_test_corrupt_word = 0;
			sim.bus_test_corrupt_xor = 0x00000080u;
		} else if (scenario_is(scenario,
		    "bus-reset-read-timeout")) {
			sim.bus_test_read_timeout = 1;
		} else if (scenario_is(scenario, "bus-reset-read-crc")) {
			sim.bus_test_read_crc = 1;
		} else if (scenario_is(scenario,
		    "bus-reset-read-status")) {
			sim.bus_test_read_status = 1;
		}
	} else if (scenario_is(scenario, "bus-reset-reset-stuck")) {
		sim.bus_test_write_timeout = 1;
		sim.bus_test_reset_stuck = 1;
	} else if (scenario_is(scenario, "bus-reset-inhibit")) {
		sim.bus_test_write_timeout = 1;
		sim.bus_test_reset_no_inhibit_clear = 1;
	} else if (scenario_is(scenario, "bus-reset-write-crc")) {
		sim.bus_test_data_crc = 1;
	} else if (scenario_is(scenario, "post-drain-cmd12-silent")) {
		sim.mb_no_cc = 1;
	} else if (scenario_is(scenario, "bus-reset-drain-pass") ||
	    scenario_is(scenario, "bus-reset-drain-cmd12-silent")) {
		sim.bus_test_write_timeout = 1;
		if (scenario_is(scenario, "bus-reset-drain-cmd12-silent")) {
			sim.mb_no_cc = 1;
		}
	} else if (scenario_is(scenario, "bus-reset-drain-inhibit")) {
		sim.bus_test_write_timeout = 1;
		sim.bus_test_reset_no_inhibit_clear = 1;
	} else if (scenario_is(scenario, "cmd3-timeline-clean") ||
	    scenario_is(scenario, "cmd3-timeline-reinit")) {
		host.cmd3_timeline_enabled = 1;
	} else if (scenario_is(scenario, "cmd3-timeline-stale-cc")) {
		host.cmd3_timeline_enabled = 1;
		sim.cmd3_stale_cc = 1;
	} else if (scenario_is(scenario, "cmd3-timeline-timeout") ||
	    scenario_is(scenario, "cmd3-timeline-short-budget") ||
	    scenario_is(scenario, "cmd3-timeline-saturation")) {
		host.cmd3_timeline_enabled = 1;
		sim.cmd3_no_cc = 1;
	} else if (scenario_is(scenario, "cmd3-timeline-mixed")) {
		/* The no-retry timeline capture must refuse a configuration
		 * that also enables the historical CMD3 replay seam. */
		host.cmd3_timeline_enabled = 1;
		host.cmd3_retry_enabled = 1;
	}

	sim.trace_armed = 1;
	result = gta4l_emmc_init(&host);

	if (scenario_is(scenario, "write-sector-success") ||
	    scenario_is(scenario, "write-sector-crc") ||
	    scenario_is(scenario, "write-sector-timeout") ||
	    scenario_is(scenario, "write-sector-no-tc") ||
	    scenario_is(scenario, "write-sector-r1-error") ||
	    scenario_is(scenario, "write-sector-fifo-stall") ||
	    scenario_is(scenario, "write-sector-fifo-partial") ||
	    scenario_is(scenario, "write-sector-cmd13-retry") ||
	    scenario_is(scenario, "write-sector-cmd13-stuck") ||
	    scenario_is(scenario, "write-sector-never-ready") ||
	    scenario_is(scenario, "write-sector-cmd13-slow-ready") ||
	    scenario_is(scenario, "write-sector-recover-crc") ||
	    scenario_is(scenario, "write-sector-out-of-range")) {
		static const uint8_t pattern[4] = {0x5a, 0x3c, 0xa5, 0xc3};
		uint8_t sector[GTA4L_EMMC_BLOCK_BYTES];
		uint32_t lba = 0x100u;

		if (scenario_is(scenario, "write-sector-crc")) {
			sim.write_data_crc = 1;
		} else if (scenario_is(scenario, "write-sector-timeout")) {
			sim.write_data_timeout = 1;
		} else if (scenario_is(scenario, "write-sector-no-tc")) {
			sim.write_no_tc = 1;
		} else if (scenario_is(scenario, "write-sector-r1-error")) {
			sim.write_response_error = 1;
		} else if (scenario_is(scenario, "write-sector-fifo-stall")) {
			sim.write_fifo_stall = 1;
		} else if (scenario_is(scenario, "write-sector-fifo-partial")) {
			sim.write_fifo_stall_after = 40u;
		} else if (scenario_is(scenario, "write-sector-cmd13-retry")) {
			sim.cmd13_timeout_once = 1;
		} else if (scenario_is(scenario, "write-sector-cmd13-stuck")) {
			sim.cmd13_timeout_all = 1;
		} else if (scenario_is(scenario, "write-sector-never-ready")) {
			sim.cmd13_never_ready = 1;
		} else if (scenario_is(scenario,
		    "write-sector-cmd13-slow-ready")) {
			sim.cmd13_ready_after = 20u;
		} else if (scenario_is(scenario, "write-sector-recover-crc")) {
			sim.write_data_crc = 1;
			sim.write_latch_inhibit = 1;
		} else if (scenario_is(scenario, "write-sector-out-of-range")) {
			lba = sim.sector_count;
		}
		memset(sector, 0, sizeof(sector));
		memcpy(sector, pattern, sizeof(pattern));
		result = gta4l_emmc_write_sector(&host, lba, sector);
		if (scenario_is(scenario, "write-sector-success")) {
			check(result == GTA4L_EMMC_OK, "CMD24 write failed");
			check(sim.write_lba == lba,
			    "CMD24 argument mismatch");
			check(sim.last_cmd == GTA4L_EMMC_CMD13,
			    "CMD24 was not followed by the ready check");
			check(sim.write_words ==
			    GTA4L_EMMC_BLOCK_BYTES / 4u,
			    "CMD24 did not drain the full block");
			check(memcmp(sim.write_sector, sector,
			    sizeof(sector)) == 0,
			    "CMD24 sector content mismatch");
			check(host.write_phase == 3u && host.write_fed == 128u,
			    "successful CMD24 phase/count mismatch");
			check(host.cmd13_attempts == 1u &&
			    host.cmd13_timeouts == 0u,
			    "successful CMD13 attempt count mismatch");
		} else if (scenario_is(scenario, "write-sector-crc")) {
			check(result == GTA4L_EMMC_ERR_DATA_CRC,
			    "CMD24 data CRC was not reported");
			check(host.write_phase == 0u && host.write_fed == 0u,
			    "data error fed the FIFO");
		} else if (scenario_is(scenario, "write-sector-timeout")) {
			check(result == GTA4L_EMMC_ERR_DATA_TIMEOUT,
			    "CMD24 data timeout was not reported");
			check(host.write_phase == 0u && host.write_fed == 0u,
			    "data timeout fed the FIFO");
		} else if (scenario_is(scenario, "write-sector-no-tc")) {
			check(result == GTA4L_EMMC_ERR_DATA_TIMEOUT,
			    "withheld TC did not end at the data bound");
			check(host.write_phase == 2u && host.write_fed == 128u,
			    "TC timeout phase/count mismatch");
		} else if (scenario_is(scenario, "write-sector-r1-error")) {
			check(result == GTA4L_EMMC_ERR_CARD_STATUS,
			    "CMD24 R1 error was not reported");
			check(sim.write_words == 0,
			    "a bad R1 still queued buffer words");
			check(host.write_phase == 0u && host.write_fed == 0u,
			    "R1 error phase/count mismatch");
		} else if (scenario_is(scenario, "write-sector-fifo-stall")) {
			check(result == GTA4L_EMMC_ERR_DATA_TIMEOUT,
			    "stalled buffer space was not reported");
			check(sim.write_words == 0,
			    "a stalled FIFO accepted a word");
			check(host.write_phase == 1u && host.write_fed == 0u,
			    "FIFO stall phase/count mismatch");
		} else if (scenario_is(scenario, "write-sector-fifo-partial")) {
			check(result == GTA4L_EMMC_ERR_DATA_TIMEOUT,
			    "partial FIFO stall was not reported");
			check(sim.write_words == 40u,
			    "partial FIFO stall word count mismatch");
			check(host.write_phase == 1u && host.write_fed == 40u,
			    "partial FIFO stall phase/count mismatch");
		} else if (scenario_is(scenario, "write-sector-cmd13-retry")) {
			check(result == GTA4L_EMMC_OK,
			    "CMD13 retry did not recover");
			check(sim.cmd13_timeout_count == 1u,
			    "expected exactly one injected CMD13 timeout");
			check(host.cmd13_attempts == 2u &&
			    host.cmd13_timeouts == 1u,
			    "CMD13 retry counters mismatch");
			check(sim.cmd24_count == 1u,
			    "CMD13 retry replayed CMD24");
		} else if (scenario_is(scenario, "write-sector-cmd13-stuck")) {
			check(result == GTA4L_EMMC_ERR_CMD_TIMEOUT,
			    "persistent CMD13 timeout was not reported");
			check(host.cmd13_attempts == 3u &&
			    host.cmd13_timeouts == 3u,
			    "CMD13 timeout bound mismatch");
			check(sim.cmd24_count == 1u,
			    "CMD13 timeout replayed CMD24");
		} else if (scenario_is(scenario, "write-sector-never-ready")) {
			check(result == GTA4L_EMMC_ERR_CARD_NOT_READY,
			    "never-ready card was not reported");
		} else if (scenario_is(scenario,
		    "write-sector-cmd13-slow-ready")) {
			check(result == GTA4L_EMMC_OK,
			    "slow-ready card did not recover");
			check(host.cmd13_attempts == 21u,
			    "slow-ready poll count mismatch");
			check(sim.cmd24_count == 1u,
			    "slow-ready replayed CMD24");
		} else if (scenario_is(scenario, "write-sector-recover-crc")) {
			uint8_t recovered[GTA4L_EMMC_BLOCK_BYTES];

			check(result == GTA4L_EMMC_ERR_DATA_CRC,
			    "recovery scenario did not hit the CRC");
			check(sim.reset_cmd_count != 0u,
			    "recovery did not reset the command circuit");
			check(sim.cmd_inhibit == 0 &&
			    sim.bus_test_dat_inhibit == 0,
			    "recovery left an inhibit latched");
			check(sim.cmd24_count == 1u,
			    "recovery replayed CMD24");
			sim.write_data_crc = 0;
			check(gta4l_emmc_read_block(&host, 0x100u,
			    recovered) == GTA4L_EMMC_OK,
			    "read after recovery failed");
		} else {
			check(result == GTA4L_EMMC_ERR_ARG,
			    "out-of-range CMD24 was not refused");
		}
		if (failures != 0) {
			return 1;
		}
		printf("PASS %s\n", scenario);
		return 0;
	}

	if (scenario_is(scenario, "write-multi-success") ||
	    scenario_is(scenario, "write-multi-no-cmd23") ||
	    scenario_is(scenario, "write-multi-crc")) {
		uint8_t multi[GTA4L_EMMC_MAX_MULTI_BLOCKS *
		    GTA4L_EMMC_BLOCK_BYTES];
		uint32_t lba = 0x200u;
		uint32_t blocks = GTA4L_EMMC_MAX_MULTI_BLOCKS;
		uint32_t i;

		for (i = 0; i < sizeof(multi); i++) {
			multi[i] = (uint8_t)(i * 7u + 3u);
		}
		if (scenario_is(scenario, "write-multi-no-cmd23")) {
			sim.cmd23_error = 1;
		} else if (scenario_is(scenario, "write-multi-crc")) {
			sim.write_data_crc = 1;
		}
		result = gta4l_emmc_write_blocks(&host, lba, blocks, multi);
		if (scenario_is(scenario, "write-multi-success")) {
			check(result == GTA4L_EMMC_OK, "CMD25 write failed");
			check(sim.cmd23_count == blocks,
			    "CMD23 count mismatch");
			check(sim.cmd25_count == 1u, "CMD25 count mismatch");
			check(sim.write_multi_blocks == blocks,
			    "CMD25 block count mismatch");
			check(memcmp(sim.write_multi, multi,
			    sizeof(multi)) == 0, "CMD25 data mismatch");
			check(sim.last_cmd == GTA4L_EMMC_CMD13,
			    "CMD25 was not followed by the ready check");
		} else if (scenario_is(scenario,
		    "write-multi-no-cmd23")) {
			check(result == GTA4L_EMMC_ERR_NO_CMD23,
			    "CMD23 refusal was not reported");
			check(sim.cmd25_count == 0u,
			    "CMD23 refusal still sent CMD25");
		} else {
			check(result == GTA4L_EMMC_ERR_DATA_CRC,
			    "CMD25 data CRC was not reported");
		}
		if (failures != 0) {
			return 1;
		}
		printf("PASS %s\n", scenario);
		return 0;
	}

	if (scenario_is(scenario, "success") ||
	    scenario_is(scenario, "read-arg") ||
	    scenario_is(scenario, "read-without-init") ||
	    scenario_is(scenario, "read-data-timeout") ||
	    scenario_is(scenario, "read-data-crc") ||
	    scenario_is(scenario, "read-late-fifo-error") ||
	    scenario_is(scenario, "read-no-tc") ||
	    scenario_is(scenario, "read-no-brr") ||
	    scenario_is(scenario, "read-repeat") ||
	    scenario_is(scenario, "read-ext-csd") ||
	    scenario_is(scenario, "read-pio-settle") ||
	    scenario_is(scenario, "read-out-of-range") ||
	    scenario_is(scenario, "read-last-block") ||
	    scenario_is(scenario, "multi-args") ||
	    scenario_is(scenario, "multi-without-init") ||
	    scenario_is(scenario, "multi-last-block") ||
	    scenario_is(scenario, "multi-success") ||
	    scenario_is(scenario, "multi-repeat") ||
	    scenario_is(scenario, "multi-timing-s21") ||
	    scenario_is(scenario, "multi-data-timeout") ||
	    scenario_is(scenario, "multi-data-crc") ||
	    scenario_is(scenario, "multi-late-error") ||
	    scenario_is(scenario, "multi-drain-tc") ||
	    scenario_is(scenario, "multi-drain-brr") ||
	    scenario_is(scenario, "multi-drain-error") ||
	    scenario_is(scenario, "multi-drain-stall") ||
	    scenario_is(scenario, "multi-stop-tc-only") ||
	    scenario_is(scenario, "multi-stop-late-cc") ||
	    scenario_is(scenario, "multi-stop-busy-timeout") ||
	    scenario_is(scenario, "multi-stop-crc") ||
	    scenario_is(scenario, "multi-stop-late-error") ||
	    scenario_is(scenario, "multi-card-status") ||
	    scenario_is(scenario, "bus-width-4") ||
	    scenario_is(scenario, "bus-width-8") ||
	    scenario_is(scenario, "bus-width-1-unwind") ||
	    scenario_is(scenario, "bus-width-cmd6-error") ||
	    scenario_is(scenario, "bus-width-stuck") ||
	    scenario_is(scenario, "bus-width-verified-4") ||
	    scenario_is(scenario, "bus-width-verified-mismatch") ||
	    scenario_is(scenario, "bus-width-verified-rollback-fail") ||
	    scenario_is(scenario, "bus-width-verified-cmd6-error") ||
	    scenario_is(scenario, "bus-width-recover") ||
	    scenario_is(scenario, "bus-width-recover-unproven") ||
	    scenario_is(scenario, "bus-width-recover-mismatch") ||
	    scenario_is(scenario, "bus-width-recover-retry") ||
	    scenario_is(scenario, "bus-width-recover-cmd6-error") ||
	    scenario_is(scenario, "bus-width-busy") ||
	    scenario_is(scenario, "bus-width-invalid") ||
	    scenario_is(scenario, "bus-width-without-init") ||
	    scenario_is(scenario, "bus-test-4") ||
	    scenario_is(scenario, "bus-test-8") ||
	    scenario_is(scenario, "bus-test-data-timeout") ||
	    scenario_is(scenario, "bus-test-data-crc") ||
	    scenario_is(scenario, "bus-test-status") ||
	    scenario_is(scenario, "bus-test-read-timeout") ||
	    scenario_is(scenario, "bus-test-read-crc") ||
	    scenario_is(scenario, "bus-test-verified-crc") ||
	    scenario_is(scenario, "bus-test-read-status") ||
	    scenario_is(scenario, "bus-test-mismatch-4") ||
	    scenario_is(scenario, "bus-test-mismatch-8") ||
	    scenario_is(scenario, "bus-test-mismatch-1") ||
	    scenario_is(scenario, "bus-reset-pass") ||
	    scenario_is(scenario, "bus-reset-mismatch") ||
	    scenario_is(scenario, "bus-reset-read-timeout") ||
	    scenario_is(scenario, "bus-reset-read-crc") ||
	    scenario_is(scenario, "bus-reset-read-status") ||
	    scenario_is(scenario, "bus-reset-reset-stuck") ||
	    scenario_is(scenario, "bus-reset-inhibit") ||
	    scenario_is(scenario, "bus-reset-write-crc") ||
	    scenario_is(scenario, "bus-reset-normal") ||
	    scenario_is(scenario, "bus-reset-width") ||
	    scenario_is(scenario, "bus-reset-arg") ||
	    scenario_is(scenario, "bus-reset-without-init") ||
	    scenario_is(scenario, "post-drain-clean") ||
	    scenario_is(scenario, "post-drain-cmd12-silent") ||
	    scenario_is(scenario, "post-drain-cmd13-crc") ||
	    scenario_is(scenario, "post-drain-inhibit-exempt") ||
	    scenario_is(scenario, "post-drain-without-init") ||
	    scenario_is(scenario, "bus-reset-drain-pass") ||
	    scenario_is(scenario, "bus-reset-drain-cmd12-silent") ||
	    scenario_is(scenario, "bus-reset-drain-inhibit") ||
	    scenario_is(scenario, "bus-test-width") ||
	    scenario_is(scenario, "bus-test-1bit") ||
	    scenario_is(scenario, "bus-test-1bit-width") ||
	    scenario_is(scenario, "hs-timing-enter") ||
	    scenario_is(scenario, "hs-timing-stuck") ||
	    scenario_is(scenario, "hs-timing-cmd6-error") ||
	    scenario_is(scenario, "hs-timing-clock-busy") ||
	    scenario_is(scenario, "hs-timing-arg") ||
	    scenario_is(scenario, "power-delayed-bus") ||
	    scenario_is(scenario, "power-bus-then-io") ||
	    scenario_is(scenario, "power-wrong-io-then-correct") ||
	    scenario_is(scenario, "pad-switch-off") ||
	    scenario_is(scenario, "signaling-3v3") ||
	    scenario_is(scenario, "vendor-mclk-hs400") ||
	    scenario_is(scenario, "vendor-hc-select-en") ||
	    scenario_is(scenario, "cmd1-not-ready-then-ready") ||
	    scenario_is(scenario, "cmd1-crc-retire") ||
	    scenario_is(scenario, "cmd1-crc-retire-not-ready") ||
	    scenario_is(scenario, "cmd1-clear-invalidates-window") ||
	    scenario_is(scenario, "reinit-clears-windows") ||
	    scenario_is(scenario, "warm-from-held") ||
	    scenario_is(scenario, "cmd3-timeline-clean") ||
	    scenario_is(scenario, "cmd3-timeline-reinit") ||
	    scenario_is(scenario, "cmd2-normalized") ||
	    scenario_is(scenario, "cmd3-identify") ||
	    scenario_is(scenario, "cmd3-stale-cc") ||
	    scenario_is(scenario, "cmd3-enable-readback") ||
	    scenario_is(scenario, "cmd3-retry-clean") ||
	    scenario_is(scenario, "cmd3-retry-pass") ||
	    scenario_is(scenario, "cmd7-cc-then-tc") ||
	    scenario_is(scenario, "cmd7-tc-then-cc") ||
	    scenario_is(scenario, "cmd7-simultaneous") ||
	    scenario_is(scenario, "cmd7-terminal-change") ||
	    scenario_is(scenario, "cmd7-last-poll") ||
	    scenario_is(scenario, "cmd7-delayed-release") ||
	    scenario_is(scenario, "cmd7-dat0-late-release") ||
	    scenario_is(scenario, "cmd7-stale-status") ||
	    scenario_is(scenario, "cmd0-irrelevant-tc") ||
	    scenario_is(scenario, "cmd2-irrelevant-tc") ||
	    scenario_is(scenario, "cmd3-irrelevant-tc") ||
	    scenario_is(scenario, "cmd1-timeout-recover")) {
		check(result == GTA4L_EMMC_OK, "initialization failed");
		if (result != GTA4L_EMMC_OK) {
			fprintf(stderr, "init result %d\n", result);
			return 1;
		}
	}

	if (scenario_is(scenario, "success")) {
		check(sim.cmd_issue_time_us[GTA4L_EMMC_CMD3] -
		    sim.cmd_issue_time_us[GTA4L_EMMC_CMD2] >=
		    GTA4L_EMMC_LOW_CLK_SETTLE_US,
		    "CMD2 did not keep the low-clock settle");
		check(sim.cmd_issue_time_us[GTA4L_EMMC_CMD13] -
		    sim.cmd_issue_time_us[GTA4L_EMMC_CMD3] >=
		    GTA4L_EMMC_LOW_CLK_SETTLE_US,
		    "CMD3 did not keep the low-clock settle");
		check(sim.cmd_issue_time_us[GTA4L_EMMC_CMD7] -
		    sim.cmd_issue_time_us[GTA4L_EMMC_CMD9] >=
		    GTA4L_EMMC_LOW_CLK_SETTLE_US,
		    "CMD9 did not keep the low-clock settle");
		check(host.rca == GTA4L_EMMC_DEFAULT_RCA,
		    "RCA is not the assigned value");
		check(sim.cmd3_argument == (GTA4L_EMMC_DEFAULT_RCA << 16),
		    "CMD3 argument did not carry the RCA");
		check(host.capacity_blocks == 61071360u, "capacity mismatch");
		check(host.ext_csd_rev == 8u, "EXT_CSD revision mismatch");
		check(host.bus_width == 0u, "bus width mismatch");
		check(host.partition_config == 0u,
		    "partition access is not the user area");
		check(host.data_sector_size_4k == 0u,
		    "unexpected 4 KiB data sector size");
		check(host.cid[0] == 0x15010044u &&
		    host.cid[1] == 0x5836384Du &&
		    host.cid[2] == 0x42009005u &&
		    host.cid[3] == 0xF4661900u,
		    "CID long-response normalization mismatch");
		check(host.cmd2_capture_valid == 1u,
		    "successful init did not capture the CMD2 window");
		check(host.cmd2_raw_response[0] == 0x05F46619u &&
		    host.cmd2_raw_response[1] == 0x4D420090u &&
		    host.cmd2_raw_response[2] == 0x44583638u &&
		    host.cmd2_raw_response[3] == 0x00150100u,
		    "CMD2 raw capture is not the standard SDHCI layout");
		check(host.pre_cmd3_capture_valid == 1u,
		    "successful init did not capture the pre-CMD3 state");
		check(host.poll_capture_valid == 1u,
		    "successful init did not record the CMD3 poll");
		check(host.poll_index == GTA4L_EMMC_CMD3,
		    "recorded poll is not for CMD3");
		check(host.poll_iterations == 1u,
		    "immediately-complete CMD3 poll did not stop on the first "
		    "sample");
		check((host.poll_first_normal & GTA4L_EMMC_INT_CC) != 0,
		    "CMD3 poll did not observe the completion");
		check(host.timeout_capture_valid == 0u,
		    "successful CMD3 recorded a timeout capture");
		check(host.csd[0] == 0xD0270132u &&
		    host.csd[1] == 0x0F5903FFu &&
		    host.csd[2] == 0xF6DBFFEFu &&
		    host.csd[3] == 0x8E404000u,
		    "CSD long-response normalization mismatch");
		check(sim.gcc[SIM_GCC_APPS_CFG / 4u] ==
		    0x00002017u, "RCG CFG is not 400 kHz");
		check(sim.gcc[SIM_GCC_APPS_M / 4u] == 0x00000001u,
		    "RCG M mismatch");
		check(sim.gcc[SIM_GCC_APPS_N / 4u] == 0x000000FCu,
		    "RCG N mismatch");
		check(sim.gcc[SIM_GCC_APPS_D / 4u] == 0x000000FBu,
		    "RCG D mismatch");
		check(sim.tlmm[0] == 0x00009FE4u,
		    "SDC1 pad config mismatch");
		check(sim.power_ack == (GTA4L_EMMC_PWRCTL_ACK_BUS |
		    GTA4L_EMMC_PWRCTL_ACK_IO), "power ack mismatch");
		check(sim.card_clock_enabled == 1, "card clock not enabled");
		check(sim.card_clock_before_power == 0,
		    "card clock enabled before power");
		check(sim.card_clock_time_us >=
		    sim.power_ack_time_us + SIM_POWER_SETTLE_US,
		    "card clock enabled before the power settle delay");
		check(sim.access_violation == 0,
		    "core used a wrong register width or unaligned access");
		check(sim.command_error == 0,
		    "core sent a command with wrong encoding or state");
		check(sim.normal_enable == (GTA4L_EMMC_INT_CC |
		    GTA4L_EMMC_INT_TC | SIM_INT_BWR |
		    GTA4L_EMMC_INT_BRR),
		    "normal status enables are not set for polling");
		check(sim.error_enable == GTA4L_EMMC_INT_ERR_MASK,
		    "error status enables are not set for polling");
		check(sim.normal_signal == 0u && sim.error_signal == 0u,
		    "interrupt signalling is not suppressed");
		check((sim_read16(&sim, GTA4L_EMMC_SPACE_SDHCI,
		    GTA4L_EMMC_REG_HOST_CONTROL2) & SIM_CTRL_VDD_180) != 0,
		    "1.8 V signalling is not selected");
		check((sim_read32(&sim, GTA4L_EMMC_SPACE_SDHCI,
		    GTA4L_EMMC_REG_CORE_VENDOR_SPEC) &
		    (SIM_PAD_PWR_SWITCH_EN | SIM_PAD_PWR_SWITCH)) ==
		    (SIM_PAD_PWR_SWITCH_EN | SIM_PAD_PWR_SWITCH),
		    "fixed-1.8 V pad power switch is not selected");
		check((sim_read32(&sim, GTA4L_EMMC_SPACE_SDHCI,
		    GTA4L_EMMC_REG_CORE_DLL_CONFIG) &
		    (SIM_DLL_RST | SIM_DLL_PDN)) ==
		    (SIM_DLL_RST | SIM_DLL_PDN),
		    "low-speed DLL is not reset and powered down");
		check((sim_read32(&sim, GTA4L_EMMC_SPACE_SDHCI,
		    GTA4L_EMMC_REG_CORE_VENDOR_SPEC) &
		    SIM_VENDOR_MCLK_SEL_MASK) ==
		    SIM_VENDOR_MCLK_SEL_DFLT,
		    "vendor MCLK is not the low-speed default");
		check((sim_read32(&sim, GTA4L_EMMC_SPACE_SDHCI,
		    GTA4L_EMMC_REG_CORE_VENDOR_SPEC) &
		    (SIM_VENDOR_HC_SELECT_IN_EN |
		    SIM_VENDOR_HC_SELECT_IN_MASK)) == 0,
		    "HC_SELECT_IN override was not cleared");
		check((sim_read32(&sim, GTA4L_EMMC_SPACE_SDHCI,
		    GTA4L_EMMC_REG_CORE_VENDOR_SPEC) &
		    SIM_VENDOR_CLK_PWRSAVE) == 0,
		    "clock power-save is still set");
		check(sim_read32(&sim, GTA4L_EMMC_SPACE_SDHCI,
		    GTA4L_EMMC_REG_CORE_VENDOR_SPEC) ==
		    (SIM_VENDOR_SPEC_POR | SIM_PAD_PWR_SWITCH_EN |
		    SIM_PAD_PWR_SWITCH),
		    "vendor register is not the normalized POR value");
		check((sim_read32(&sim, GTA4L_EMMC_SPACE_SDHCI,
		    GTA4L_EMMC_REG_CORE_VENDOR_SPEC3) &
		    SIM_VENDOR3_PWRSAVE_DLL) == 0,
		    "CDCLP533 DLL power-save bit is still set");
		check(sim.bcr_reset == 1,
		    "GCC SDCC1 block reset was not asserted");
		check(sim.bcr_deasserted == 1,
		    "GCC SDCC1 block reset was not deasserted");
		check(sim.bcr_assert_pending == 0,
		    "GCC SDCC1 block reset was left asserted");
		check(sim.bcr_reasserted == 0,
		    "GCC SDCC1 block reset was asserted twice");
		check((sim.bcr_short_pulse == 0) &&
		    (sim.bcr_pulse_us >= SIM_BCR_DELAY_US),
		    "GCC SDCC1 reset pulse is shorter than 200 us");
		check(sim.sdhci_before_bcr_deassert == 0,
		    "SDHCI was accessed before the block reset deassert");
		check(sim.sdhci_before_clocks == 0,
		    "SDHCI was accessed before both branch clocks were verified");
		check(sim.dll_rst_written == 1,
		    "DLL reset was never requested");
		check(sim.dll_pdn_written == 1,
		    "DLL power-down was never requested");
		check(sim.dll_pdn_before_rst == 0,
		    "DLL power-down was requested before the DLL reset");
		check(host.last_step == GTA4L_EMMC_STEP_READY,
		    "protocol step did not reach READY");
		check(host.fail_valid == 0,
		    "successful init recorded a command failure");
		check(host.cmd1_attempts == 1u,
		    "successful init did not report one CMD1 attempt");
		check(host.cmd1_timeouts == 0u,
		    "successful init reported a CMD1 timeout");
		check(host.ocr == (GTA4L_EMMC_OCR_VALUE | 0x80000000u),
		    "successful init did not cache the ready OCR");
		check(sim.cmd0_time_us >=
		    sim.card_clock_time_us + SIM_CARD_CLOCK_SETTLE_US +
		    SIM_CMD0_DELAY_US,
		    "CMD0 was sent before the card-clock/CMD0 delays");
		check(sim.cmd1_time_us >=
		    sim.cmd0_time_us + SIM_CMD0_POST_DELAY_US,
		    "CMD1 was sent before the CMD0 post delay");
		check(sim.last_cmd == GTA4L_EMMC_CMD8,
		    "initialization did not end with CMD8");
		check(sim.last_cmd_argument == 0u,
		    "CMD8 argument is not zero");
		check(sim.log_count > 0, "no log events");

		result = gta4l_emmc_read_block(&host, 0, block0);
		check(result == GTA4L_EMMC_OK, "block 0 read failed");
		if (result == GTA4L_EMMC_OK) {
			check_block(&sim, 0, block0, "block 0");
			check(sim.last_cmd_argument == 0u,
			    "CMD17 block 0 argument mismatch");
		}
		result = gta4l_emmc_read_block(&host, 1, block1);
		check(result == GTA4L_EMMC_OK, "block 1 read failed");
		if (result == GTA4L_EMMC_OK) {
			check_block(&sim, 1, block1, "block 1");
			check(sim.last_cmd_argument == 1u,
			    "CMD17 block 1 argument mismatch");
		}
		check(sim.last_cmd == GTA4L_EMMC_CMD17,
		    "last command is not CMD17");
	} else if (scenario_is(scenario, "signaling-3v3")) {
		check((sim_read16(&sim, GTA4L_EMMC_SPACE_SDHCI,
		    GTA4L_EMMC_REG_HOST_CONTROL2) & SIM_CTRL_VDD_180) == 0,
		    "3.3 V signalling unexpectedly has VDD_180 set");
		check((sim_read32(&sim, GTA4L_EMMC_SPACE_SDHCI,
		    GTA4L_EMMC_REG_CORE_VENDOR_SPEC) &
		    (SIM_PAD_PWR_SWITCH_EN | SIM_PAD_PWR_SWITCH)) == 0,
		    "pad power switch is set for 3.3 V signalling");
		/* With no VDD_180 transition the controller raises only
		 * BUS_ON; Linux still acknowledges BUS_SUCCESS and
		 * IO_SUCCESS for that implicit IO-high completion. */
		check(sim.power_ack == (GTA4L_EMMC_PWRCTL_ACK_BUS |
		    GTA4L_EMMC_PWRCTL_ACK_IO),
		    "bus-only power request was not acknowledged as BUS+IO");
		check(sim.pwr_status == 0,
		    "a power/IO request was left pending");
	} else if (scenario_is(scenario, "pad-switch-off")) {
		check((sim_read16(&sim, GTA4L_EMMC_SPACE_SDHCI,
		    GTA4L_EMMC_REG_HOST_CONTROL2) & SIM_CTRL_VDD_180) != 0,
		    "1.8 V signalling is not selected");
		check((sim_read32(&sim, GTA4L_EMMC_SPACE_SDHCI,
		    GTA4L_EMMC_REG_CORE_VENDOR_SPEC) &
		    (SIM_PAD_PWR_SWITCH_EN | SIM_PAD_PWR_SWITCH)) == 0,
		    "pad power switch is set with the policy disabled");
	} else if (scenario_is(scenario, "vendor-mclk-hs400")) {
		check((sim_read32(&sim, GTA4L_EMMC_SPACE_SDHCI,
		    GTA4L_EMMC_REG_CORE_VENDOR_SPEC) &
		    SIM_VENDOR_MCLK_SEL_MASK) ==
		    SIM_VENDOR_MCLK_SEL_DFLT,
		    "HS400 MCLK selection was not restored to the default");
		check(sim_read32(&sim, GTA4L_EMMC_SPACE_SDHCI,
		    GTA4L_EMMC_REG_CORE_VENDOR_SPEC) ==
		    (SIM_VENDOR_SPEC_POR | SIM_PAD_PWR_SWITCH_EN |
		    SIM_PAD_PWR_SWITCH),
		    "vendor register is not the normalized POR value");
	} else if (scenario_is(scenario, "vendor-hc-select-en")) {
		check((sim_read32(&sim, GTA4L_EMMC_SPACE_SDHCI,
		    GTA4L_EMMC_REG_CORE_VENDOR_SPEC) &
		    (SIM_VENDOR_HC_SELECT_IN_EN |
		    SIM_VENDOR_HC_SELECT_IN_MASK)) == 0,
		    "enabled HC_SELECT_IN override was not cleared");
		check((sim_read32(&sim, GTA4L_EMMC_SPACE_SDHCI,
		    GTA4L_EMMC_REG_CORE_VENDOR_SPEC) &
		    SIM_VENDOR_CLK_PWRSAVE) == 0,
		    "clock power-save was not cleared");
		check(sim_read32(&sim, GTA4L_EMMC_SPACE_SDHCI,
		    GTA4L_EMMC_REG_CORE_VENDOR_SPEC) ==
		    (SIM_VENDOR_SPEC_POR | SIM_PAD_PWR_SWITCH_EN |
		    SIM_PAD_PWR_SWITCH),
		    "vendor register is not the normalized POR value");
	} else if (scenario_is(scenario, "cmd1-timeout-recover")) {
		check(sim.cmd1_timeouts_remaining == 0u,
		    "the injected CMD1 timeout was never consumed");
		check(host.fail_valid == 0,
		    "a recovered CMD1 timeout left a failure record");
		check(host.cmd1_attempts == 2u,
		    "recovered CMD1 run did not report two attempts");
		check(host.cmd1_timeouts == 1u,
		    "recovered CMD1 run did not report one timeout");
		check(host.ocr == (GTA4L_EMMC_OCR_VALUE | 0x80000000u),
		    "recovered CMD1 run did not cache the ready OCR");
		check(host.last_step == GTA4L_EMMC_STEP_READY,
		    "recovered CMD1 run did not reach READY");
		check(host.capacity_blocks == 61071360u,
		    "recovered CMD1 run did not enumerate the card");
	} else if (scenario_is(scenario, "cmd1-not-ready-then-ready")) {
		check(sim.cmd1_not_ready_remaining == 0u,
		    "the injected not-ready CMD1 replies were not consumed");
		check(host.cmd1_attempts == 3u,
		    "not-ready CMD1 run did not report three attempts");
		check(host.cmd1_timeouts == 0u,
		    "not-ready CMD1 run reported a timeout");
		check(host.ocr == (GTA4L_EMMC_OCR_VALUE | 0x80000000u),
		    "not-ready CMD1 run did not cache the ready OCR");
		check(host.cmd1_response_valid == 1u,
		    "ready CMD1 raw window was not marked valid");
		check(host.pre_cmd2_response_valid == 1u,
		    "pre-CMD2 raw window was not marked valid");
		check(host.cmd1_response[0] ==
		    (GTA4L_EMMC_OCR_VALUE | 0x80000000u),
		    "ready CMD1 raw window does not hold the OCR");
		check(host.last_step == GTA4L_EMMC_STEP_READY,
		    "not-ready CMD1 run did not reach READY");
		check(host.capacity_blocks == 61071360u,
		    "not-ready CMD1 run did not enumerate the card");
	} else if (scenario_is(scenario, "cmd1-not-ready-then-ready-crc")) {
		check(sim.cmd1_not_ready_remaining == 0u,
		    "not-ready+CRC run did not consume the injected replies");
		check(host.cmd1_attempts == 3u,
		    "not-ready+CRC run did not report three attempts");
		check(host.cmd1_timeouts == 0u,
		    "not-ready+CRC run reported a timeout");
		check(host.cmd1_response_valid == 1u,
		    "not-ready+CRC run did not mark the final CMD1 window "
		    "valid");
		check(host.pre_cmd2_response_valid == 1u,
		    "not-ready+CRC run did not capture the pre-CMD2 window");
		check(host.cmd1_response[0] ==
		    (GTA4L_EMMC_OCR_VALUE | 0x80000000u),
		    "not-ready+CRC run lost the ready CMD1 OCR");
		check(host.fail_index == GTA4L_EMMC_CMD2,
		    "not-ready+CRC run did not capture CMD2");
		check(host.fail_command == 0x0209u,
		    "not-ready+CRC CMD2 encoding mismatch");
		check(host.fail_step == GTA4L_EMMC_STEP_CMD1,
		    "not-ready+CRC failure step is not CMD1");
		check(host.fail_response[0] !=
		    host.pre_cmd2_response[0] ||
		    host.fail_response[1] !=
		    host.pre_cmd2_response[1] ||
		    host.fail_response[2] !=
		    host.pre_cmd2_response[2] ||
		    host.fail_response[3] !=
		    host.pre_cmd2_response[3],
		    "not-ready+CRC failed window equals the pre-CMD2 window");
	} else if (scenario_is(scenario, "cmd1-crc-retire")) {
		check(sim.cmd1_crc_retire_us ==
		    (int)GTA4L_EMMC_CMD1_CRC_RETIRE_US,
		    "CRC-retire timing model was not active");
		check(host.cmd1_attempts == 1u,
		    "CRC-retire run did not use one CMD1 attempt");
		check(host.cmd1_timeouts == 0u,
		    "CRC-retire run reported a CMD1 timeout");
		check(host.ocr == (GTA4L_EMMC_OCR_VALUE | 0x80000000u),
		    "CRC-retire run did not cache the ready OCR");
		check(host.last_step == GTA4L_EMMC_STEP_READY,
		    "CRC-retire run did not reach READY");
		check(host.capacity_blocks == 61071360u,
		    "CRC-retire run did not enumerate the card");
		check(sim.cmd1_crc_retire_pending == 0,
		    "CRC-retire model did not arm and retire");
		check(sim.cmd2_time_us >= sim.cmd1_ready_time_us +
		    GTA4L_EMMC_CMD1_CRC_RETIRE_US,
		    "CMD2 was issued before the CRC-retire interval");
	} else if (scenario_is(scenario, "cmd1-crc-retire-not-ready")) {
		check(sim.cmd1_crc_retire_us ==
		    (int)GTA4L_EMMC_CMD1_CRC_RETIRE_US,
		    "not-ready CRC-retire timing model was not active");
		check(sim.cmd1_not_ready_remaining == 0u,
		    "not-ready CRC-retire run did not consume the replies");
		check(host.cmd1_attempts == 3u,
		    "not-ready CRC-retire run did not use three attempts");
		check(sim.cmd1_attempt_count == 3u,
		    "not-ready CRC-retire command count is not three");
		check(sim.cmd1_attempt_time_us[1] -
		    sim.cmd1_attempt_time_us[0] == 1000u,
		    "first not-ready CMD1 gap was not 1000 us");
		check(sim.cmd1_attempt_time_us[2] -
		    sim.cmd1_attempt_time_us[1] == 1000u,
		    "second not-ready CMD1 gap was not 1000 us");
		check(sim.cmd2_time_us >= sim.cmd1_ready_time_us +
		    GTA4L_EMMC_CMD1_CRC_RETIRE_US,
		    "CMD2 was issued before the CRC-retire interval");
		check(host.capacity_blocks == 61071360u,
		    "not-ready CRC-retire run did not enumerate the card");
		check(sim.cmd1_crc_retire_pending == 0,
		    "not-ready CRC-retire model did not arm and retire");
	} else if (scenario_is(scenario, "cmd1-clear-invalidates-window")) {
		check(host.cmd1_response_valid == 1u,
		    "CMD1 window was not marked valid before the clear");
		check(host.cmd1_response[0] ==
		    (GTA4L_EMMC_OCR_VALUE | 0x80000000u),
		    "CMD1 window did not survive the later status clear");
		check(host.pre_cmd2_response_valid == 1u,
		    "pre-CMD2 window was not marked valid");
		check(host.pre_cmd2_response[0] == 0u &&
		    host.pre_cmd2_response[1] == 0u &&
		    host.pre_cmd2_response[2] == 0u &&
		    host.pre_cmd2_response[3] == 0u,
		    "pre-CMD2 window was not cleared by the normal-status "
		    "write");
		check(host.last_step == GTA4L_EMMC_STEP_READY,
		    "cleared-window run did not reach READY");
	} else if (scenario_is(scenario, "reinit-clears-windows")) {
		check(host.cmd1_response_valid == 1u &&
		    host.pre_cmd2_response_valid == 1u,
		    "initial run did not produce both response windows");
		check(host.cmd7_pre_capture_valid == 1u &&
		    host.cmd7_poll_capture_valid == 1u &&
		    host.cmd7_term_capture_valid == 1u,
		    "initial run did not produce the CMD7 captures");
		check(host.cmd7_trace_count != 0u,
		    "initial run did not record a CMD7 trace");
		result = gta4l_emmc_controller_init(&host);
		check(result == GTA4L_EMMC_OK, "reinitialization failed");
		check(host.cmd1_response_valid == 0u,
		    "reinit did not clear the CMD1 window validity");
		check(host.pre_cmd2_response_valid == 0u,
		    "reinit did not clear the pre-CMD2 window validity");
		check(host.cmd7_pre_capture_valid == 0u &&
		    host.cmd7_poll_capture_valid == 0u &&
		    host.cmd7_term_capture_valid == 0u,
		    "reinit did not clear the CMD7 capture validity");
		check(host.cmd7_cc_valid == 0u && host.cmd7_tc_valid == 0u,
		    "reinit left the CMD7 completion flags");
		check(host.cmd7_trace_count == 0u &&
		    host.cmd7_trace_overflow == 0u,
		    "reinit left the CMD7 trace");
		check(host.cmd1_response[0] == 0u &&
		    host.cmd1_response[1] == 0u &&
		    host.cmd1_response[2] == 0u &&
		    host.cmd1_response[3] == 0u,
		    "reinit left CMD1 window data");
		check(host.pre_cmd2_response[0] == 0u &&
		    host.pre_cmd2_response[1] == 0u &&
		    host.pre_cmd2_response[2] == 0u &&
		    host.pre_cmd2_response[3] == 0u,
		    "reinit left pre-CMD2 window data");
		check(host.cmd7_pre_response[0] == 0u &&
		    host.cmd7_pre_response[1] == 0u &&
		    host.cmd7_pre_response[2] == 0u &&
		    host.cmd7_pre_response[3] == 0u &&
		    host.cmd7_term_response[0] == 0u &&
		    host.cmd7_term_response[1] == 0u &&
		    host.cmd7_term_response[2] == 0u &&
		    host.cmd7_term_response[3] == 0u,
		    "reinit left CMD7 response windows");
	} else if (scenario_is(scenario, "warm-from-held")) {
		check(sim.cmd0_time_us != 0u,
		    "warm-from-held run did not issue CMD0");
		check(sim.ext_csd[SIM_BUS_WIDTH_OFF] == 0u,
		    "CMD0 did not reset the card bus width");
		check(sim.ext_csd[SIM_HS_TIMING_OFF] == 0u,
		    "CMD0 did not reset the card HS timing");
		check(host.bus_width == GTA4L_EMMC_EXT_CSD_BUS_WIDTH_1,
		    "warm-from-held identification was not 1-bit");
		check((sim.sdhci[GTA4L_EMMC_REG_HOST_CONTROL] &
		    (SIM_HOST_CONTROL_4BIT | SIM_HOST_CONTROL_8BIT)) == 0u,
		    "warm-from-held host kept a wide bus selection");
		result = gta4l_emmc_read_block(&host, 0, block0);
		check(result == GTA4L_EMMC_OK,
		    "warm-from-held block 0 read failed");
		if (result == GTA4L_EMMC_OK) {
			check_block(&sim, 0, block0, "block 0");
		}
	} else if (scenario_is(scenario, "power-delayed-bus") ||
	    scenario_is(scenario, "power-bus-then-io")) {
		check(sim.bus_acked == 1,
		    "bus power-on completion was not acknowledged");
		check(sim.pwr_status == 0,
		    "a power/IO request was left pending");
		check(sim.card_clock_enabled == 1, "card clock not enabled");
		if (scenario_is(scenario, "power-bus-then-io")) {
			/* The IO request arrives after the old two-read
			 * quiet window; the core must still handle it. */
			check(sim.io_delayed_emitted == 1,
			    "late IO request was never handled");
			check(sim.io_poll_count >= 5u,
			    "late IO request did not arrive after the quiet window");
		}
	} else if (scenario_is(scenario, "power-wrong-io-then-correct")) {
		check(sim.bus_acked == 1,
		    "bus power-on completion was not acknowledged");
		check(sim.io_delayed_emitted == 1,
		    "correct-level IO request was never handled");
		check(sim.pwr_status == 0,
		    "a power/IO request was left pending");
		check(sim.card_clock_enabled == 1, "card clock not enabled");
		check(sim.power_ack == GTA4L_EMMC_PWRCTL_ACK_IO,
		    "last ack was not the correct-level IO acknowledgement");
	} else if (scenario_is(scenario, "power-wrong-io")) {
		check(result == GTA4L_EMMC_ERR_POWER,
		    "wrong-level IO request was accepted");
		check(sim.card_clock_enabled == 0,
		    "card clock enabled after a wrong-level IO request");
	} else if (scenario_is(scenario, "power-late-bus-only") ||
	    scenario_is(scenario, "power-io-then-wrong") ||
	    scenario_is(scenario, "power-opposite-io")) {
		check(result == GTA4L_EMMC_ERR_POWER,
		    "a later or contradictory IO level was accepted");
		check(sim.card_clock_enabled == 0,
		    "card clock enabled after a later/contradictory IO level");
		if (scenario_is(scenario, "power-late-bus-only")) {
			check(sim.bus_delayed_emitted == 1,
			    "late standalone bus request was never emitted");
		}
		if (scenario_is(scenario, "power-io-then-wrong")) {
			check(sim.io_delayed_emitted == 1,
			    "late wrong-level IO request was never emitted");
		}
	} else if (scenario_is(scenario, "power-unchanged-1v8-bus-only")) {
		check(result == GTA4L_EMMC_ERR_POWER,
		    "unchanged VDD_180 accepted a wrong IO level");
		check(sim.card_clock_enabled == 0,
		    "card clock enabled after an unchanged-bit wrong level");
	} else if (scenario_is(scenario, "power-wrong-io-on-ack")) {
		check(result == GTA4L_EMMC_ERR_POWER,
		    "wrong-level IO request raised on ack was accepted");
		check(sim.ack_io_injected == 1,
		    "ack-time IO request was never injected");
		check(sim.card_clock_enabled == 0,
		    "card clock enabled after an ack-time wrong level");
	} else if (scenario_is(scenario, "power-churn")) {
		check(result == GTA4L_EMMC_ERR_POWER,
		    "churned power loop did not fail");
		check(sim.churn_count > 100u,
		    "churn did not keep requests pending");
	} else if (scenario_is(scenario, "read-arg")) {
		result = gta4l_emmc_read_block(&host, 0x100000000ULL, block0);
		check(result == GTA4L_EMMC_ERR_ARG, "overflow block was accepted");
	} else if (scenario_is(scenario, "read-out-of-range")) {
		result = gta4l_emmc_read_block(&host, host.capacity_blocks,
		    block0);
		check(result == GTA4L_EMMC_ERR_ARG,
		    "block at capacity was accepted");
	} else if (scenario_is(scenario, "read-last-block")) {
		result = gta4l_emmc_read_block(&host,
		    (uint64_t)host.capacity_blocks - 1u, block0);
		check(result == GTA4L_EMMC_OK, "last block read failed");
		if (result == GTA4L_EMMC_OK) {
			check_block(&sim, host.capacity_blocks - 1u, block0,
			    "last block");
		}
	} else if (scenario_is(scenario, "read-without-init")) {
		struct gta4l_emmc_host empty;

		memset(&empty, 0, sizeof(empty));
		empty.ops = &sim_ops;
		empty.context = &sim;
		result = gta4l_emmc_read_block(&empty, 0, block0);
		check(result == GTA4L_EMMC_ERR_ARG,
		    "read without init was accepted");
	} else if (scenario_is(scenario, "read-data-timeout")) {
		sim.data_timeout = 1;
		result = gta4l_emmc_read_block(&host, 0, block0);
		check(result == GTA4L_EMMC_ERR_DATA_TIMEOUT,
		    "data timeout not reported");
		check(host.fail_valid == 1, "read timeout was not captured");
		check(host.fail_index == GTA4L_EMMC_CMD17,
		    "read timeout did not capture CMD17");
		check(host.fail_command == 0x113Au,
		    "timed-out CMD17 encoding mismatch");
		check(host.fail_step == GTA4L_EMMC_STEP_READY,
		    "CMD17 timeout step is not READY");
	} else if (scenario_is(scenario, "read-data-crc")) {
		sim.data_crc = 1;
		result = gta4l_emmc_read_block(&host, 0, block0);
		check(result == GTA4L_EMMC_ERR_DATA_CRC,
		    "data CRC not reported");
		check(host.fail_valid == 1,
		    "read data CRC failure was not captured");
		check(host.fail_index == GTA4L_EMMC_CMD17,
		    "read data CRC failure did not capture CMD17");
		check(host.fail_command == 0x113Au,
		    "CMD17 encoded command mismatch");
		check((host.fail_error &
		    GTA4L_EMMC_INT_ERR_DATA_CRC) != 0,
		    "captured error is not DATA_CRC");
		check(host.fail_step == GTA4L_EMMC_STEP_READY,
		    "CMD17 failure step is not READY");
	} else if (scenario_is(scenario, "read-late-fifo-error")) {
		/* The error becomes visible on the last FIFO word read, after
		 * the in-loop error sample. It must still be reported. */
		sim.data_late_error_words =
		    (int)(GTA4L_EMMC_BLOCK_BYTES / 4u);
		result = gta4l_emmc_read_block(&host, 0, block0);
		check(result == GTA4L_EMMC_ERR_DATA_CRC,
		    "late FIFO error not reported");
		check(host.fail_valid == 1,
		    "late FIFO error was not captured");
		check(host.fail_index == GTA4L_EMMC_CMD17,
		    "late FIFO error did not capture CMD17");
		check((host.fail_error &
		    GTA4L_EMMC_INT_ERR_DATA_CRC) != 0,
		    "captured late FIFO error is not DATA_CRC");
	} else if (scenario_is(scenario, "read-no-tc")) {
		sim.no_tc = 1;
		result = gta4l_emmc_read_block(&host, 0, block0);
		check(result == GTA4L_EMMC_ERR_DATA_TIMEOUT,
		    "missing TC not reported");
		check(host.fail_valid == 1, "missing TC was not captured");
		check(host.fail_index == GTA4L_EMMC_CMD17,
		    "missing TC did not capture CMD17");
		check(host.fail_command == 0x113Au,
		    "missing-TC CMD17 encoding mismatch");
		check(host.fail_step == GTA4L_EMMC_STEP_READY,
		    "CMD17 missing-TC step is not READY");
	} else if (scenario_is(scenario, "read-no-brr")) {
		sim.no_brr = 1;
		result = gta4l_emmc_read_block(&host, 0, block0);
		check(result == GTA4L_EMMC_ERR_DATA_TIMEOUT,
		    "missing BRR not reported");
		check(host.fail_valid == 1, "missing BRR was not captured");
		check(host.fail_index == GTA4L_EMMC_CMD17,
		    "missing BRR did not capture CMD17");
		check(host.fail_command == 0x113Au,
		    "missing-BRR CMD17 encoding mismatch");
		check(host.fail_step == GTA4L_EMMC_STEP_READY,
		    "CMD17 missing-BRR step is not READY");
	} else if (scenario_is(scenario, "read-repeat")) {
		result = gta4l_emmc_read_block(&host, 5, block5);
		check(result == GTA4L_EMMC_OK, "first read failed");
		if (result == GTA4L_EMMC_OK) {
			check_block(&sim, 5, block5, "block 5 first");
		}
		memset(block5, 0, sizeof(block5));
		result = gta4l_emmc_read_block(&host, 5, block5);
		check(result == GTA4L_EMMC_OK, "second read failed");
		if (result == GTA4L_EMMC_OK) {
			check_block(&sim, 5, block5, "block 5 second");
		}
	} else if (scenario_is(scenario, "multi-args")) {
		uint32_t before = sim.cmd_count;

		result = gta4l_emmc_read_multi(&host, 0x100000000ULL, 1u,
		    mb_blocks);
		check(result == GTA4L_EMMC_ERR_ARG,
		    "multi-block start overflow was accepted");
		result = gta4l_emmc_read_multi(&host, host.capacity_blocks, 1u,
		    mb_blocks);
		check(result == GTA4L_EMMC_ERR_ARG,
		    "multi-block start at capacity was accepted");
		result = gta4l_emmc_read_multi(&host,
		    (uint64_t)host.capacity_blocks - 1u, 2u, mb_blocks);
		check(result == GTA4L_EMMC_ERR_ARG,
		    "multi-block count past capacity was accepted");
		result = gta4l_emmc_read_multi(&host, 2u, 0u, mb_blocks);
		check(result == GTA4L_EMMC_ERR_ARG,
		    "zero-block multi-block read was accepted");
		result = gta4l_emmc_read_multi(&host, 2u, 0x10000u, mb_blocks);
		check(result == GTA4L_EMMC_ERR_ARG,
		    "oversized multi-block count was accepted");
		check(sim.cmd_count == before,
		    "a rejected multi-block argument issued a command");
	} else if (scenario_is(scenario, "multi-without-init")) {
		struct gta4l_emmc_host empty;

		memset(&empty, 0, sizeof(empty));
		empty.ops = &sim_ops;
		empty.context = &sim;
		result = gta4l_emmc_read_multi(&empty, 0, 1u, mb_blocks);
		check(result == GTA4L_EMMC_ERR_ARG,
		    "multi-block read without init was accepted");
	} else if (scenario_is(scenario, "multi-last-block")) {
		result = gta4l_emmc_read_multi(&host,
		    (uint64_t)host.capacity_blocks - 3u, 3u, mb_blocks);
		check(result == GTA4L_EMMC_OK, "multi-block tail read failed");
		if (result == GTA4L_EMMC_OK) {
			check_multi_block(mb_blocks,
			    host.capacity_blocks - 3u, 3u,
			    "multi-block tail");
			check(host.multi_block == 2u,
			    "tail multi-block ordinal mismatch");
			check(sim.mb_issued_block_count == 3u,
			    "tail block count register mismatch");
		}
	} else if (scenario_is(scenario, "adma-success") ||
	    scenario_is(scenario, "adma-error") ||
	    scenario_is(scenario, "adma-no-tc") ||
	    scenario_is(scenario, "adma-length") ||
	    scenario_is(scenario, "adma-crc") ||
	    scenario_is(scenario, "adma-arg")) {
		uint32_t adma_blocks = 64u;
		uint32_t adma_entries = 2u;
		uint32_t adma_entry_bytes = 16384u;

		sim_dma_region_count = 0;
		memset(adma_table, 0, sizeof(adma_table));
		memset(adma_dest, 0xA5, sizeof(adma_dest));
		sim_adma_build(adma_table, 0x00200000u, adma_blocks,
		    adma_entry_bytes, adma_entries);
		if (scenario_is(scenario, "adma-length")) {
			adma_table[2] = 0xFFu;
			adma_table[3] = 0x01u;
		}
		if (scenario_is(scenario, "adma-error")) {
			sim.adma_error_at = 1;
		}
		if (scenario_is(scenario, "adma-no-tc")) {
			sim.adma_no_tc = 1;
		}
		if (scenario_is(scenario, "adma-crc")) {
			sim.data_crc = 1;
		}
		sim_dma_register(0x00100000u, adma_table,
		    sizeof(adma_table));
		sim_dma_register(0x00200000u, adma_dest,
		    sizeof(adma_dest));
		result = gta4l_emmc_read_multi_adma(&host, 2u, adma_blocks,
		    scenario_is(scenario, "adma-arg") ? 0u : 0x00100000u,
		    64u, &adma);
		check((sim_read8(&sim, GTA4L_EMMC_SPACE_SDHCI,
		    GTA4L_EMMC_REG_HOST_CONTROL) &
		    SIM_HOST_DMA_MASK) == 0u,
		    "ADMA select was not cleared on exit");
		if (scenario_is(scenario, "adma-arg")) {
			check(result == GTA4L_EMMC_ERR_ARG,
			    "ADMA zero table was accepted");
		} else if (scenario_is(scenario, "adma-success")) {
			check(result == GTA4L_EMMC_OK,
			    "ADMA success read failed");
			check_adma_blocks(adma_dest, 2u, adma_blocks,
			    "ADMA success");
			check(adma.completed_blocks == adma_blocks,
			    "ADMA completed block count mismatch");
			check(adma.stop_attempted == 1u,
			    "ADMA success did not stop the card");
			check(sim.mb_stop_count == 1,
			    "ADMA success did not issue one CMD12");
			check(adma.adma_error == 0u,
			    "ADMA success reported an error status");
			/* gta4l-emmc-irq absent: the interrupt hooks exist
			 * but are never consulted and nothing is signalled. */
			check(sim.irq_begin_calls == 0u &&
			    sim.irq_wait_calls == 0u,
			    "polled ADMA consulted the interrupt hooks");
			check(sim.normal_signal == 0u &&
			    sim.error_signal == 0u,
			    "polled ADMA enabled interrupt signalling");
		} else if (scenario_is(scenario, "adma-error")) {
			check(result == GTA4L_EMMC_ERR_ADMA,
			    "descriptor fault did not map to ERR_ADMA");
			check(adma.fail_desc == 1u,
			    "ADMA failing descriptor index mismatch");
			check(adma.adma_error == SIM_ADMA_ERR_TDAT,
			    "ADMA error status mismatch");
			check(adma.stop_attempted == 1u,
			    "ADMA fault did not attempt CMD12");
			check(adma.reset_data_result == GTA4L_EMMC_OK,
			    "ADMA fault did not reset the data circuit");
		} else if (scenario_is(scenario, "adma-no-tc")) {
			check(result == GTA4L_EMMC_ERR_DATA_TIMEOUT,
			    "missing ADMA TC did not time out");
			check(adma.stop_attempted == 1u,
			    "ADMA timeout did not attempt CMD12");
			check(adma.reset_data_result == GTA4L_EMMC_OK,
			    "ADMA timeout did not reset the data circuit");
		} else if (scenario_is(scenario, "adma-length")) {
			check(result == GTA4L_EMMC_ERR_ADMA,
			    "ADMA length mismatch was accepted");
			check((adma.adma_error &
			    SIM_ADMA_ERR_LENGTH) != 0u,
			    "ADMA length error bit is missing");
			check(adma.fail_desc == 0u,
			    "ADMA length failure descriptor mismatch");
		} else if (scenario_is(scenario, "adma-crc")) {
			check(result == GTA4L_EMMC_ERR_DATA_CRC,
			    "ADMA data CRC was not reported");
			check(adma.adma_error == 0u,
			    "ADMA data CRC reported a descriptor error");
		}
	} else if (scenario_is(scenario, "adma-write-success") ||
	    scenario_is(scenario, "adma-write-error") ||
	    scenario_is(scenario, "adma-write-no-tc") ||
	    scenario_is(scenario, "adma-write-length") ||
	    scenario_is(scenario, "adma-write-crc") ||
	    scenario_is(scenario, "adma-write-card-status") ||
	    scenario_is(scenario, "adma-write-no-cmd23") ||
	    scenario_is(scenario, "adma-write-arg")) {
		uint32_t adma_blocks = 8u;
		uint32_t byte;

		sim_dma_region_count = 0;
		memset(adma_table, 0, sizeof(adma_table));
		memset(adma_src, 0x3C, adma_blocks * GTA4L_EMMC_BLOCK_BYTES);
		sim_adma_build(adma_table, 0x00200000u, adma_blocks,
		    4096u, 1u);
		if (scenario_is(scenario, "adma-write-length")) {
			adma_table[2] = 0xFFu;
			adma_table[3] = 0x01u;
		}
		if (scenario_is(scenario, "adma-write-error")) {
			sim.adma_error_at = 0;
		}
		if (scenario_is(scenario, "adma-write-no-tc")) {
			sim.adma_no_tc = 1;
		}
		if (scenario_is(scenario, "adma-write-crc")) {
			sim.write_data_crc = 1;
		}
		if (scenario_is(scenario, "adma-write-card-status")) {
			sim.write_response_error = 1;
		}
		if (scenario_is(scenario, "adma-write-no-cmd23")) {
			sim.cmd23_error = 1;
		}
		sim_dma_register(0x00100000u, adma_table,
		    sizeof(adma_table));
		sim_dma_register(0x00200000u, adma_src,
		    sizeof(adma_src));
		result = gta4l_emmc_write_blocks_adma(&host, 2u, adma_blocks,
		    scenario_is(scenario, "adma-write-arg") ? 0u :
		    0x00100000u, 8u, &adma);
		check((sim_read8(&sim, GTA4L_EMMC_SPACE_SDHCI,
		    GTA4L_EMMC_REG_HOST_CONTROL) &
		    SIM_HOST_DMA_MASK) == 0u,
		    "ADMA write select was not cleared on exit");
		if (scenario_is(scenario, "adma-write-arg")) {
			check(result == GTA4L_EMMC_ERR_ARG,
			    "ADMA write zero table was accepted");
		} else if (scenario_is(scenario, "adma-write-success")) {
			check(result == GTA4L_EMMC_OK,
			    "ADMA write success failed");
			check(adma.completed_blocks == adma_blocks,
			    "ADMA write completed block count mismatch");
			check(adma.stop_attempted == 0u,
			    "CMD23-bounded write attempted a stop");
			check(sim.cmd23_count == adma_blocks,
			    "ADMA write CMD23 count mismatch");
			check(sim.cmd25_count == 1,
			    "ADMA write did not issue one CMD25");
			check(sim.write_multi_words ==
			    adma_blocks * (GTA4L_EMMC_BLOCK_BYTES / 4u),
			    "ADMA write captured word count mismatch");
			for (byte = 0; byte <
			    adma_blocks * GTA4L_EMMC_BLOCK_BYTES; byte++) {
				if (sim.write_multi[byte] != adma_src[byte]) {
					break;
				}
			}
			check(byte == adma_blocks * GTA4L_EMMC_BLOCK_BYTES,
			    "ADMA write data does not match the source");
			check(adma.adma_error == 0u,
			    "ADMA write success reported an error status");
		} else if (scenario_is(scenario, "adma-write-error")) {
			check(result == GTA4L_EMMC_ERR_ADMA,
			    "ADMA write descriptor fault was not ERR_ADMA");
			check(adma.fail_desc == 0u,
			    "ADMA write failing descriptor mismatch");
			check(adma.adma_error == SIM_ADMA_ERR_TDAT,
			    "ADMA write error status mismatch");
			check(adma.completed_blocks == 0u,
			    "faulted ADMA write claimed completed blocks");
		} else if (scenario_is(scenario, "adma-write-no-tc")) {
			check(result == GTA4L_EMMC_ERR_DATA_TIMEOUT,
			    "missing ADMA write TC did not time out");
			check(adma.completed_blocks == 0u,
			    "timed-out ADMA write claimed completed blocks");
		} else if (scenario_is(scenario, "adma-write-length")) {
			check(result == GTA4L_EMMC_ERR_ADMA,
			    "ADMA write length mismatch was accepted");
			check((adma.adma_error & SIM_ADMA_ERR_LENGTH) != 0u,
			    "ADMA write length error bit is missing");
		} else if (scenario_is(scenario, "adma-write-crc")) {
			check(result == GTA4L_EMMC_ERR_DATA_CRC,
			    "ADMA write data CRC was not reported");
			check(adma.completed_blocks == 0u,
			    "CRC-failed ADMA write claimed completed blocks");
		} else if (scenario_is(scenario, "adma-write-card-status")) {
			check(result == GTA4L_EMMC_ERR_CARD_STATUS,
			    "ADMA write R1 error was not reported");
		} else if (scenario_is(scenario, "adma-write-no-cmd23")) {
			check(result == GTA4L_EMMC_ERR_NO_CMD23,
			    "ADMA write CMD23 refusal did not map to NO_CMD23");
			check(sim.cmd25_count == 0,
			    "CMD23 refusal still issued CMD25");
			check(sim.write_multi_words == 0u,
			    "CMD23 refusal wrote data");
		}
	} else if (scenario_is(scenario, "adma-irq-off") ||
	    scenario_is(scenario, "adma-irq-success") ||
	    scenario_is(scenario, "adma-irq-early") ||
	    scenario_is(scenario, "adma-irq-error") ||
	    scenario_is(scenario, "adma-irq-no-tc") ||
	    scenario_is(scenario, "adma-irq-lost") ||
	    scenario_is(scenario, "adma-irq-refused") ||
	    scenario_is(scenario, "adma-write-irq-success")) {
		adma_irq_scenario(&sim, &host, scenario, adma_table,
		    adma_dest, sizeof(adma_dest), adma_src);
	} else if (scenario_is(scenario, "multi-success") ||
	    scenario_is(scenario, "multi-repeat") ||
	    scenario_is(scenario, "multi-timing-s21")) {
		if (scenario_is(scenario, "multi-timing-s21")) {
			sim.buffer_read_cost_us = 1;
			sim.mb_last_brr_delay_us = 1000;
			host.timing_capture = 1;
			gta4l_emmc_capture_diag_regs(&host);
			check(host.diag_valid == 1u,
			    "S2.1 diagnostic snapshot was not marked valid");
			check(host.diag_host_control ==
			    (uint32_t)sim.sdhci[GTA4L_EMMC_REG_HOST_CONTROL],
			    "S2.1 Host Control readback mismatch");
			check(host.diag_clock_control ==
			    ((uint32_t)sim.sdhci[
			    GTA4L_EMMC_REG_CLOCK_CONTROL] |
			    ((uint32_t)sim.sdhci[
			    GTA4L_EMMC_REG_CLOCK_CONTROL + 1u] << 8)),
			    "S2.1 Clock Control readback mismatch");
			check(host.diag_rcg_cfg ==
			    sim.gcc[GTA4L_EMMC_GCC_SDCC1_APPS_CFG / 4u],
			    "S2.1 GCC RCG readback mismatch");
		}
		result = gta4l_emmc_read_multi(&host, 2u,
		    SIM_MB_TEST_BLOCKS, mb_blocks);
		check(result == GTA4L_EMMC_OK, "multi-block read failed");
		if (result == GTA4L_EMMC_OK) {
			check_multi_block(mb_blocks, 2u, SIM_MB_TEST_BLOCKS,
			    "multi-block");
			check(host.multi_block == SIM_MB_TEST_BLOCKS - 1u,
			    "completed multi-block ordinal mismatch");
			check(host.multi_stop_result == GTA4L_EMMC_OK,
			    "clean CMD12 stop was not recorded as success");
			check(host.multi_stop_valid == 1u,
			    "CMD12 stop was not marked attempted");
			check(host.multi_stop_capture_valid == 1u,
			    "CMD12 terminal state was not captured");
			check(host.multi_stop_command == 0x0C1Bu,
			    "CMD12 encoding mismatch");
			check(host.multi_stop_argument == 0u,
			    "CMD12 argument is not zero");
			check((host.multi_stop_normal &
			    (GTA4L_EMMC_INT_CC | GTA4L_EMMC_INT_TC)) ==
			    (GTA4L_EMMC_INT_CC | GTA4L_EMMC_INT_TC),
			    "CMD12 terminal state lost CC or TC");
			check(sim.mb_stop_count == 1,
			    "the explicit CMD12 stop was not issued");
			check(sim.mb_issued_block_size == 512u,
			    "multi-block sector size register mismatch");
			check(sim.mb_issued_block_count ==
			    SIM_MB_TEST_BLOCKS,
			    "multi-block count register mismatch");
			check(sim.mb_argument == 2u,
			    "multi-block start LBA mismatch");
			check(sim.auto_cmd12_seen == 0,
			    "AUTO_CMD12 was enabled");
			check(sim.mb_dat_inhibit == 0,
			    "DAT inhibit survived the CMD12 stop");
		}
		if (scenario_is(scenario, "multi-timing-s21")) {
			check(host.timing_polls > 0u,
			    "S2.1 did not count poll iterations");
			check(host.timing_delays > 0u,
			    "S2.1 did not count the 10 us delays");
			check(host.timing_delays <= host.timing_polls,
			    "S2.1 counted more delays than poll iterations");
			check(host.timing_brr_wait_ticks > 0u,
			    "S2.1 did not accumulate the BRR wait");
			check(host.timing_drain_ticks > 0u,
			    "S2.1 did not accumulate the FIFO drain");
			check(host.timing_data_ticks > 0u,
			    "S2.1 lost the data phase");
			check(host.timing_brr_wait_ticks +
			    host.timing_drain_ticks <= host.timing_data_ticks,
			    "S2.1 BRR+drain exceeds the data phase");
			host.timing_capture = 0;
		}
		if (scenario_is(scenario, "multi-repeat")) {
			uint32_t before = (uint32_t)sim.mb_stop_count;

			memset(mb_blocks, 0, sizeof(mb_blocks));
			result = gta4l_emmc_read_multi(&host, 5u, 4u,
			    mb_blocks);
			check(result == GTA4L_EMMC_OK,
			    "second multi-block read failed");
			if (result == GTA4L_EMMC_OK) {
				check_multi_block(mb_blocks, 5u, 4u,
				    "multi-block second");
				check(sim.mb_stop_count == (int)(before + 1u),
				    "second multi-block read did not stop");
				check(host.multi_block == 3u,
				    "second multi-block ordinal mismatch");
			}
		}
	} else if (scenario_is(scenario, "multi-data-timeout") ||
	    scenario_is(scenario, "multi-data-crc") ||
	    scenario_is(scenario, "multi-late-error")) {
		if (scenario_is(scenario, "multi-data-timeout")) {
			sim.data_timeout = 1;
		}
		if (scenario_is(scenario, "multi-data-crc")) {
			sim.data_crc = 1;
		}
		result = gta4l_emmc_read_multi(&host, 2u,
		    SIM_MB_TEST_BLOCKS, mb_blocks);
		if (scenario_is(scenario, "multi-data-timeout")) {
			check(result == GTA4L_EMMC_ERR_DATA_TIMEOUT,
			    "multi-block data timeout not reported");
		} else {
			check(result == GTA4L_EMMC_ERR_DATA_CRC,
			    "multi-block data CRC not reported");
		}
		check(host.fail_valid == 1,
		    "multi-block data failure was not captured");
		check(host.fail_index == GTA4L_EMMC_CMD18,
		    "multi-block data failure did not capture CMD18");
		check(host.fail_command == 0x123Au,
		    "CMD18 encoding mismatch");
		check(host.fail_step == GTA4L_EMMC_STEP_READY,
		    "multi-block data failure step is not READY");
		check(host.multi_block ==
		    (scenario_is(scenario, "multi-late-error") ? 4u : 0u),
		    "multi-block failing ordinal mismatch");
		check(host.multi_stop_result == GTA4L_EMMC_OK,
		    "CMD12 attempt result was not recorded after data error");
		check(sim.mb_stop_count == 1,
		    "no stop attempt after the multi-block data error");
	} else if (scenario_is(scenario, "multi-drain-tc") ||
	    scenario_is(scenario, "multi-drain-brr") ||
	    scenario_is(scenario, "multi-drain-error") ||
	    scenario_is(scenario, "multi-drain-stall")) {
		uint32_t expected_blocks = 0u;

		if (scenario_is(scenario, "multi-drain-brr")) {
			expected_blocks = 1u;
		}
		result = gta4l_emmc_read_multi(&host, 2u,
		    SIM_MB_TEST_BLOCKS, mb_blocks);
		if (scenario_is(scenario, "multi-drain-error")) {
			check(result == GTA4L_EMMC_ERR_DATA_CRC,
			    "drain-window data error was not reported");
			check(host.fail_valid == 1,
			    "drain-window data error was not captured");
			check(host.fail_index == GTA4L_EMMC_CMD18,
			    "drain-window data error did not capture CMD18");
			check((host.fail_error &
			    GTA4L_EMMC_INT_ERR_DATA_CRC) != 0,
			    "drain-window captured error is not DATA_CRC");
		} else if (scenario_is(scenario, "multi-drain-stall")) {
			check(result == GTA4L_EMMC_ERR_DATA_TIMEOUT,
			    "an exhausted drain window was not reported as a "
			    "data timeout");
			check(host.fail_valid == 1,
			    "an exhausted drain window was not captured");
			check(host.fail_index == GTA4L_EMMC_CMD18,
			    "drain exhaustion did not capture CMD18");
		} else {
			check(result == GTA4L_EMMC_OK,
			    "drained multi-block read failed");
			if (result == GTA4L_EMMC_OK) {
				check_multi_block(mb_blocks, 2u,
				    SIM_MB_TEST_BLOCKS,
				    "drained multi-block");
				check(host.multi_block ==
				    SIM_MB_TEST_BLOCKS - 1u,
				    "drained multi-block ordinal mismatch");
			}
		}
		check(host.multi_drain_used == 1u,
		    "post-bound drain window was not entered");
		check(host.multi_drain_resolved ==
		    ((scenario_is(scenario, "multi-drain-error") ||
		    scenario_is(scenario, "multi-drain-stall")) ? 0u : 1u),
		    "drain-resolved transfer did not record its resolution");
		check(host.multi_drain_blocks == expected_blocks,
		    "late-BRR drain did not count the drained block");
		if (scenario_is(scenario, "multi-drain-stall")) {
			check(host.multi_drain_iterations ==
			    GTA4L_EMMC_DATA_DRAIN_US /
			    GTA4L_EMMC_POLL_STEP_US,
			    "exhausted drain iteration count mismatch");
		} else {
			check(host.multi_drain_iterations > 0u &&
			    host.multi_drain_iterations <=
			    GTA4L_EMMC_DATA_DRAIN_US /
			    GTA4L_EMMC_POLL_STEP_US,
			    "drain iteration count is out of bounds");
		}
		check(host.multi_stop_result == GTA4L_EMMC_OK,
		    "CMD12 result was not recorded after the drain");
		check(sim.mb_stop_count == 1,
		    "the drain path did not issue exactly one stop");
		check(host.multi_stop_command == 0x0C1Bu,
		    "drain-path CMD12 encoding mismatch");
		check(sim.mb_dat_inhibit == 0,
		    "DAT inhibit survived the drain-path stop");
	} else if (scenario_is(scenario, "multi-deadline-data") ||
	    scenario_is(scenario, "multi-deadline-drain")) {
		if (scenario_is(scenario, "multi-deadline-drain")) {
			/* Withhold TC after initialization so the primary
			 * bound expires and the drain window is entered. */
			sim.mb_no_tc = 1;
		}
		gta4l_emmc_deadline_arm(&host,
		    scenario_is(scenario, "multi-deadline-data") ? 10u : 1100u);
		result = gta4l_emmc_read_multi(&host, 2u,
		    SIM_MB_TEST_BLOCKS, mb_blocks);
		check(result == GTA4L_EMMC_ERR_DEADLINE,
		    "multi-block deadline expiry was not reported");
		check(host.deadline_active == 1u,
		    "the read cleared the caller deadline");
		check(sim.mb_stop_count == 1,
		    "deadline expiry did not stop the card");
		check(host.multi_stop_result == GTA4L_EMMC_OK,
		    "deadline stop result was not recorded");
		check(sim.mb_dat_inhibit == 0,
		    "DAT inhibit survived the deadline stop");
		if (scenario_is(scenario, "multi-deadline-data")) {
			check(host.multi_completed < SIM_MB_TEST_BLOCKS,
			    "data deadline did not stop the prefix");
			check(host.multi_drain_used == 0u,
			    "data deadline entered the drain window");
		} else {
			check(host.multi_drain_used == 1u,
			    "drain deadline did not enter the drain window");
			check(host.multi_drain_resolved == 0u,
			    "drain deadline was recorded as resolved");
			check(host.multi_drain_iterations <
			    GTA4L_EMMC_DATA_DRAIN_US /
			    GTA4L_EMMC_POLL_STEP_US,
			    "drain deadline did not shorten the drain");
		}
		gta4l_emmc_deadline_clear(&host);
		check(host.deadline_active == 0u,
		    "deadline clear did not disarm");
	} else if (scenario_is(scenario, "multi-card-status")) {
		result = gta4l_emmc_read_multi(&host, 2u,
		    SIM_MB_TEST_BLOCKS, mb_blocks);
		check(result == GTA4L_EMMC_ERR_CARD_STATUS,
		    "multi-block R1 card status was not reported");
		check(host.multi_block == SIM_MB_TEST_BLOCKS - 1u,
		    "card-status run did not complete the data phase");
		check(host.multi_stop_result == GTA4L_EMMC_OK,
		    "card-status run did not stop cleanly");
		check(sim.mb_stop_count == 1,
		    "card-status run did not issue the explicit stop");
		check(host.fail_valid == 0u,
		    "a card status error was recorded as a controller failure");
	} else if (scenario_is(scenario, "bus-width-4")) {
		result = gta4l_emmc_set_bus_width(&host, 4u, &bus);
		check(result == GTA4L_EMMC_OK, "4-bit switch failed");
		check(sim.cmd6_count == 1u,
		    "4-bit switch did not issue exactly one CMD6");
		check(sim.cmd6_argument == 0x03B70101u,
		    "4-bit CMD6 argument mismatch");
		check(sim.ext_csd[GTA4L_EMMC_EXT_CSD_BUS_WIDTH_OFF] == 1u,
		    "4-bit CMD6 did not update the card field");
		check(bus.requested == 4u && bus.switched == 1u,
		    "4-bit switch result fields mismatch");
		check(bus.switch_result == GTA4L_EMMC_OK &&
		    bus.test_result == GTA4L_EMMC_OK,
		    "4-bit switch recorded a failure");
		check((bus.host_control & (SIM_HOST_CONTROL_4BIT |
		    SIM_HOST_CONTROL_8BIT)) ==
		    SIM_HOST_CONTROL_4BIT,
		    "4-bit HOST_CONTROL width is wrong");
		check(host.bus_width == 1u,
		    "4-bit core width was not recorded");
		check(host.last_step == GTA4L_EMMC_STEP_BUS_WIDTH,
		    "4-bit switch did not advance the step");
		result = gta4l_emmc_bus_test(&host, 4u, &bus);
		check(result == GTA4L_EMMC_OK, "4-bit bus test failed");
		check(sim.bus_test_pattern_error == 0,
		    "4-bit bus-test pattern is not 0x5a");
		check(sim.bus_test_pattern[0] == 0x0000005Au,
		    "4-bit bus-test pattern word mismatch");
		check(sim.cmd19_count == 1u && sim.cmd14_count == 1u,
		    "4-bit bus-test command counts mismatch");
		check(bus.test_word == 0x000000A5u &&
		    bus.test_expected == 0x000000A5u,
		    "4-bit bus-test result words mismatch");
		check(host.last_step == GTA4L_EMMC_STEP_BUS_TEST,
		    "4-bit bus test did not advance the step");
	} else if (scenario_is(scenario, "bus-width-8")) {
		result = gta4l_emmc_set_bus_width(&host, 8u, &bus);
		check(result == GTA4L_EMMC_OK, "8-bit switch failed");
		check(sim.cmd6_count == 1u,
		    "8-bit switch did not issue exactly one CMD6");
		check(sim.cmd6_argument == 0x03B70201u,
		    "8-bit CMD6 argument mismatch");
		check(sim.ext_csd[GTA4L_EMMC_EXT_CSD_BUS_WIDTH_OFF] == 2u,
		    "8-bit CMD6 did not update the card field");
		check(bus.requested == 8u && bus.switched == 2u,
		    "8-bit switch result fields mismatch");
		check((bus.host_control & (SIM_HOST_CONTROL_4BIT |
		    SIM_HOST_CONTROL_8BIT)) ==
		    SIM_HOST_CONTROL_8BIT,
		    "8-bit HOST_CONTROL width is wrong");
		check(host.bus_width == 2u,
		    "8-bit core width was not recorded");
		result = gta4l_emmc_bus_test(&host, 8u, &bus);
		check(result == GTA4L_EMMC_OK, "8-bit bus test failed");
		check(sim.bus_test_pattern_error == 0,
		    "8-bit bus-test pattern is not 0x55aa");
		check(sim.bus_test_pattern[0] == 0x0000AA55u &&
		    sim.bus_test_pattern[1] == 0x00000000u,
		    "8-bit bus-test pattern words mismatch");
		check(sim.cmd19_count == 1u && sim.cmd14_count == 1u,
		    "8-bit bus-test command counts mismatch");
		check(bus.test_word == 0x000055AAu &&
		    bus.test_expected == 0x000055AAu,
		    "8-bit bus-test result words mismatch");
	} else if (scenario_is(scenario, "bus-width-1-unwind")) {
		result = gta4l_emmc_set_bus_width(&host, 4u, &bus);
		check(result == GTA4L_EMMC_OK, "4-bit setup switch failed");
		result = gta4l_emmc_set_bus_width(&host, 1u, &bus);
		check(result == GTA4L_EMMC_OK, "1-bit unwind switch failed");
		check(sim.cmd6_count == 2u,
		    "unwind run did not issue two CMD6 commands");
		check(sim.cmd6_argument == 0x03B70001u,
		    "1-bit CMD6 argument mismatch");
		check(sim.ext_csd[GTA4L_EMMC_EXT_CSD_BUS_WIDTH_OFF] == 0u,
		    "1-bit CMD6 did not update the card field");
		check(bus.requested == 1u && bus.switched == 0u,
		    "1-bit unwind result fields mismatch");
		check((bus.host_control & (SIM_HOST_CONTROL_4BIT |
		    SIM_HOST_CONTROL_8BIT)) == 0u,
		    "1-bit unwind did not clear both host width bits");
		check(host.bus_width == 0u,
		    "1-bit unwind did not restore the core width");
	} else if (scenario_is(scenario, "bus-width-cmd6-error")) {
		result = gta4l_emmc_set_bus_width(&host, 4u, &bus);
		check(result == GTA4L_EMMC_ERR_CARD_STATUS,
		    "CMD6 SWITCH_ERROR was not reported");
		check(bus.switch_result == GTA4L_EMMC_ERR_CARD_STATUS,
		    "CMD6 error result field mismatch");
		check(bus.switched == 0u,
		    "failed switch recorded an unexpected readback");
		check(sim.cmd6_count == 1u,
		    "failed switch did not issue one CMD6");
		check(host.bus_width == 0u,
		    "failed switch changed the core width");
		check((sim.sdhci[GTA4L_EMMC_REG_HOST_CONTROL] &
		    (SIM_HOST_CONTROL_4BIT |
		    SIM_HOST_CONTROL_8BIT)) == 0u,
		    "failed switch changed the host width");
		check(sim.cmd19_count == 0u,
		    "a failed switch ran the bus test");
	} else if (scenario_is(scenario, "bus-width-stuck")) {
		result = gta4l_emmc_set_bus_width(&host, 4u, &bus);
		check(result == GTA4L_EMMC_ERR_BUS_WIDTH,
		    "stuck BUS_WIDTH readback was not reported");
		check(bus.switch_result == GTA4L_EMMC_ERR_BUS_WIDTH,
		    "stuck readback result field mismatch");
		check(bus.switched == 0u,
		    "stuck readback value was not recorded");
		check((bus.host_control & (SIM_HOST_CONTROL_4BIT |
		    SIM_HOST_CONTROL_8BIT)) == 0u,
		    "failed readback did not restore the reported host width");
		check((sim.sdhci[GTA4L_EMMC_REG_HOST_CONTROL] &
		    (SIM_HOST_CONTROL_4BIT |
		    SIM_HOST_CONTROL_8BIT)) == 0u,
		    "failed readback left HOST_CONTROL on the failed width");
		check(host.bus_width == 0u,
		    "failed readback changed the core width");
	} else if (scenario_is(scenario, "bus-width-verified-4")) {
		result = gta4l_emmc_set_bus_width_verified(&host, 4u, &bus);
		check(result == GTA4L_EMMC_OK,
		    "verified 4-bit switch failed");
		check(bus.verified == 1u && bus.switched == 0u,
		    "verified switch still depended on the unreadable "
		    "byte-183 value");
		check(bus.rollback_result == GTA4L_EMMC_OK,
		    "verified switch recorded a failed rollback");
		check(host.bus_width == GTA4L_EMMC_EXT_CSD_BUS_WIDTH_4,
		    "verified switch did not record the width");
		check((sim.sdhci[GTA4L_EMMC_REG_HOST_CONTROL] &
		    (SIM_HOST_CONTROL_4BIT |
		    SIM_HOST_CONTROL_8BIT)) == SIM_HOST_CONTROL_4BIT,
		    "verified switch did not apply the host width");
		check(sim.cmd6_count == 1u,
		    "verified switch issued an unexpected CMD6 count");
	} else if (scenario_is(scenario, "bus-width-verified-mismatch")) {
		result = gta4l_emmc_set_bus_width_verified(&host, 4u, &bus);
		check(result == GTA4L_EMMC_ERR_BUS_WIDTH,
		    "a differing read-only EXT_CSD property was accepted");
		check(bus.verified == 0u &&
		    bus.rollback_result == GTA4L_EMMC_OK,
		    "the failed verified switch did not roll back cleanly");
		check(host.bus_width == GTA4L_EMMC_EXT_CSD_BUS_WIDTH_1 &&
		    (sim.sdhci[GTA4L_EMMC_REG_HOST_CONTROL] &
		    (SIM_HOST_CONTROL_4BIT |
		    SIM_HOST_CONTROL_8BIT)) == 0u,
		    "the failed verified switch left the host/card wide");
		check(sim.cmd6_count == 2u,
		    "the failed verified switch did not issue the restore "
		    "CMD6");
	} else if (scenario_is(scenario,
	    "bus-width-verified-rollback-fail")) {
		result = gta4l_emmc_set_bus_width_verified(&host, 4u, &bus);
		check(result == GTA4L_EMMC_ERR_WIDTH_RESTORE,
		    "a failed restore was not reported as unknown framing");
		check(bus.rollback_result != GTA4L_EMMC_OK,
		    "the failed restore still recorded a clean rollback");
	} else if (scenario_is(scenario,
	    "bus-width-verified-cmd6-error")) {
		result = gta4l_emmc_set_bus_width_verified(&host, 4u, &bus);
		check(result == GTA4L_EMMC_ERR_WIDTH_RESTORE,
		    "a failed switch and ambiguous framing did not stop");
		check(bus.switch_result == GTA4L_EMMC_ERR_CARD_STATUS,
		    "the verified switch lost the CMD6 status error");
		check(bus.rollback_result != GTA4L_EMMC_OK,
		    "the failed restore recorded a clean rollback");
		check(sim.cmd6_count == 3u,
		    "the failed switch did not attempt both restore paths");
	} else if (scenario_is(scenario, "bus-width-recover") ||
	    scenario_is(scenario, "bus-width-recover-unproven") ||
	    scenario_is(scenario, "bus-width-recover-mismatch") ||
	    scenario_is(scenario, "bus-width-recover-retry") ||
	    scenario_is(scenario, "bus-width-recover-cmd6-error")) {
		result = gta4l_emmc_read_ext_csd(&host, ext);
		check(result == GTA4L_EMMC_OK,
		    "recover baseline read failed");
		result = gta4l_emmc_set_bus_width_verified(&host, 4u, &bus);
		check(result == GTA4L_EMMC_OK,
		    "recover setup switch failed");
		sim.bus_test_dat_inhibit = 1;
		if (scenario_is(scenario,
		    "bus-width-recover-unproven")) {
			sim.bus_test_reset_no_inhibit_clear = 1;
		}
		if (scenario_is(scenario,
		    "bus-width-recover-mismatch")) {
			sim.bus_width_recover_mismatch = 1;
		}
		if (scenario_is(scenario,
		    "bus-width-recover-retry")) {
			sim.bus_width_recover_mismatch_once = 1;
		}
		if (scenario_is(scenario,
		    "bus-width-recover-cmd6-error")) {
			sim.bus_width_switch_error = 1;
		}
		memset(&recover, 0, sizeof(recover));
		result = gta4l_emmc_set_bus_width_recover(&host, 1u, ext,
		    &recover);
		if (scenario_is(scenario, "bus-width-recover")) {
			check(result == GTA4L_EMMC_OK,
			    "clean recovery failed");
			check(recover.verified == 1u &&
			    recover.cmd6_attempts == 1u,
			    "clean recovery did not verify in one CMD6");
			check(host.bus_width == 0u,
			    "clean recovery did not update the core width");
			check(sim.bus_test_dat_inhibit == 0 &&
			    sim.cmd6_count == 2u,
			    "clean recovery did not clear the inhibit or "
			    "issue one revert");
		} else if (scenario_is(scenario,
		    "bus-width-recover-unproven")) {
			check(result == GTA4L_EMMC_ERR_WIDTH_RESTORE,
			    "a surviving inhibit was reported as a clean "
			    "recovery");
			check(recover.cmd6_attempts == 0u &&
			    recover.switch_result ==
			    GTA4L_EMMC_ERR_INHIBIT,
			    "the surviving inhibit did not stop before CMD6");
			check(sim.cmd6_count == 1u,
			    "an unproven recovery issued a CMD6");
		} else if (scenario_is(scenario,
		    "bus-width-recover-retry")) {
			check(result == GTA4L_EMMC_OK,
			    "the second recovery attempt did not pass");
			check(recover.verified == 1u &&
			    recover.cmd6_attempts == 2u,
			    "the recovery retry did not verify on the "
			    "second CMD6");
			check(host.bus_width == 0u,
			    "the recovery retry did not update the core "
			    "width");
			check(sim.cmd6_count == 3u,
			    "the recovery retry did not issue two revert "
			    "commands");
		} else if (scenario_is(scenario,
		    "bus-width-recover-cmd6-error")) {
			check(result == GTA4L_EMMC_ERR_WIDTH_RESTORE,
			    "a recovery CMD6 failure was reported as clean");
			check(recover.cmd6_attempts == 1u &&
			    recover.switch_result ==
			    GTA4L_EMMC_ERR_CARD_STATUS,
			    "the recovery CMD6 failure lost its status");
			check(host.bus_width ==
			    GTA4L_EMMC_EXT_CSD_BUS_WIDTH_4,
			    "the failed recovery changed the core width");
			check((sim.sdhci[GTA4L_EMMC_REG_HOST_CONTROL] &
			    (SIM_HOST_CONTROL_4BIT |
			    SIM_HOST_CONTROL_8BIT)) ==
			    SIM_HOST_CONTROL_4BIT,
			    "the failed recovery did not return the host to "
			    "the attempted width");
		} else {
			check(result == GTA4L_EMMC_ERR_WIDTH_RESTORE,
			    "a mismatched properties read was accepted");
			check(recover.cmd6_attempts == 2u &&
			    recover.verified == 0u,
			    "the mismatched recovery did not retry twice");
			check((sim.sdhci[GTA4L_EMMC_REG_HOST_CONTROL] &
			    (SIM_HOST_CONTROL_4BIT |
			    SIM_HOST_CONTROL_8BIT)) ==
			    SIM_HOST_CONTROL_4BIT,
			    "the mismatched recovery did not return the host "
			    "to the attempted width");
		}
	} else if (scenario_is(scenario, "bus-width-busy")) {
		result = gta4l_emmc_set_bus_width(&host, 4u, &bus);
		check(result == GTA4L_EMMC_ERR_CARD_NOT_READY,
		    "busy card after CMD6 was not reported");
		check(bus.switch_result == GTA4L_EMMC_ERR_CARD_NOT_READY,
		    "busy card result field mismatch");
		check(sim.cmd6_count == 1u,
		    "busy switch did not issue one CMD6");
		check(sim.bus_width_busy_polls != 0,
		    "busy model was consumed down to a ready card");
		check(host.bus_width == 0u,
		    "busy switch changed the core width");
		check((sim.sdhci[GTA4L_EMMC_REG_HOST_CONTROL] &
		    (SIM_HOST_CONTROL_4BIT |
		    SIM_HOST_CONTROL_8BIT)) == 0u,
		    "busy switch changed the host width");
	} else if (scenario_is(scenario, "bus-width-invalid")) {
		result = gta4l_emmc_set_bus_width(&host, 2u, &bus);
		check(result == GTA4L_EMMC_ERR_ARG,
		    "invalid two-bit width was accepted");
		check(sim.cmd6_count == 0u,
		    "invalid width issued a CMD6");
	} else if (scenario_is(scenario, "bus-width-without-init")) {
		struct gta4l_emmc_host blank;
		struct gta4l_emmc_bus_result blank_bus;

		memset(&blank, 0, sizeof(blank));
		blank.ops = &sim_ops;
		blank.context = &sim;
		result = gta4l_emmc_set_bus_width(&blank, 4u, &blank_bus);
		check(result == GTA4L_EMMC_ERR_ARG,
		    "uninitialized host accepted a switch");
		result = gta4l_emmc_bus_test(&blank, 4u, &blank_bus);
		check(result == GTA4L_EMMC_ERR_ARG,
		    "uninitialized host accepted a bus test");
		check(sim.cmd6_count == 0u && sim.cmd19_count == 0u,
		    "uninitialized host issued a command");
	} else if (scenario_is(scenario, "bus-test-4")) {
		result = gta4l_emmc_set_bus_width(&host, 4u, &bus);
		check(result == GTA4L_EMMC_OK, "4-bit setup switch failed");
		result = gta4l_emmc_bus_test(&host, 4u, &bus);
		check(result == GTA4L_EMMC_OK, "4-bit bus test failed");
		check(sim.bus_test_pattern_error == 0,
		    "4-bit bus-test pattern is not 0x5a");
		check(bus.test_word == 0x000000A5u &&
		    bus.test_expected == 0x000000A5u,
		    "4-bit bus-test result words mismatch");
		check(bus.test_result == GTA4L_EMMC_OK,
		    "4-bit bus-test result field mismatch");
	} else if (scenario_is(scenario, "bus-test-8")) {
		result = gta4l_emmc_set_bus_width(&host, 8u, &bus);
		check(result == GTA4L_EMMC_OK, "8-bit setup switch failed");
		result = gta4l_emmc_bus_test(&host, 8u, &bus);
		check(result == GTA4L_EMMC_OK, "8-bit bus test failed");
		check(sim.bus_test_pattern_error == 0,
		    "8-bit bus-test pattern is not 0x55aa");
		check(bus.test_word == 0x000055AAu &&
		    bus.test_expected == 0x000055AAu,
		    "8-bit bus-test result words mismatch");
	} else if (scenario_is(scenario, "bus-test-data-timeout")) {
		result = gta4l_emmc_set_bus_width(&host, 4u, &bus);
		check(result == GTA4L_EMMC_OK, "4-bit setup switch failed");
		result = gta4l_emmc_bus_test(&host, 4u, &bus);
		check(result == GTA4L_EMMC_ERR_DATA_TIMEOUT,
		    "CMD19 data timeout was not reported");
		check(bus.test_result == GTA4L_EMMC_ERR_DATA_TIMEOUT,
		    "CMD19 timeout result field mismatch");
		check(sim.cmd19_count == 1u && sim.cmd14_count == 0u,
		    "CMD19 timeout still issued CMD14");
		check(host.fail_valid == 1 &&
		    host.fail_index == GTA4L_EMMC_CMD19,
		    "CMD19 timeout was not captured");
	} else if (scenario_is(scenario, "bus-test-data-crc")) {
		result = gta4l_emmc_set_bus_width(&host, 4u, &bus);
		check(result == GTA4L_EMMC_OK, "4-bit setup switch failed");
		result = gta4l_emmc_bus_test(&host, 4u, &bus);
		check(result == GTA4L_EMMC_ERR_DATA_CRC,
		    "CMD19 data CRC was not reported");
		check(bus.test_result == GTA4L_EMMC_ERR_DATA_CRC,
		    "CMD19 CRC result field mismatch");
		check(sim.cmd19_count == 1u && sim.cmd14_count == 0u,
		    "CMD19 CRC still issued CMD14");
		check(host.fail_valid == 1 &&
		    host.fail_index == GTA4L_EMMC_CMD19,
		    "CMD19 data CRC was not captured");
	} else if (scenario_is(scenario, "bus-test-status")) {
		result = gta4l_emmc_set_bus_width(&host, 4u, &bus);
		check(result == GTA4L_EMMC_OK, "4-bit setup switch failed");
		result = gta4l_emmc_bus_test(&host, 4u, &bus);
		check(result == GTA4L_EMMC_ERR_CARD_STATUS,
		    "CMD19 card status was not reported");
		check(bus.test_result == GTA4L_EMMC_ERR_CARD_STATUS,
		    "CMD19 status result field mismatch");
		check(sim.cmd19_count == 1u && sim.cmd14_count == 0u,
		    "CMD19 status error still issued CMD14");
	} else if (scenario_is(scenario, "bus-test-read-timeout")) {
		result = gta4l_emmc_set_bus_width(&host, 4u, &bus);
		check(result == GTA4L_EMMC_OK, "4-bit setup switch failed");
		result = gta4l_emmc_bus_test(&host, 4u, &bus);
		check(result == GTA4L_EMMC_ERR_DATA_TIMEOUT,
		    "CMD14 data timeout was not reported");
		check(bus.test_result == GTA4L_EMMC_ERR_DATA_TIMEOUT,
		    "CMD14 timeout result field mismatch");
		check(sim.cmd19_count == 1u && sim.cmd14_count == 1u,
		    "CMD14 timeout command counts mismatch");
		check(host.fail_valid == 1 &&
		    host.fail_index == GTA4L_EMMC_CMD14,
		    "CMD14 timeout was not captured");
	} else if (scenario_is(scenario, "bus-test-read-crc")) {
		result = gta4l_emmc_set_bus_width(&host, 4u, &bus);
		check(result == GTA4L_EMMC_OK, "4-bit setup switch failed");
		result = gta4l_emmc_bus_test(&host, 4u, &bus);
		check(result == GTA4L_EMMC_ERR_DATA_CRC,
		    "CMD14 data CRC was not reported");
		check(bus.test_result == GTA4L_EMMC_ERR_DATA_CRC,
		    "CMD14 CRC result field mismatch");
		check(sim.cmd19_count == 1u && sim.cmd14_count == 1u,
		    "CMD14 CRC command counts mismatch");
	} else if (scenario_is(scenario, "bus-test-verified-crc")) {
		result = gta4l_emmc_set_bus_width(&host, 4u, &bus);
		check(result == GTA4L_EMMC_OK, "4-bit setup switch failed");
		result = gta4l_emmc_bus_test_verified(&host, 4u, &bus);
		check(result == GTA4L_EMMC_OK,
		    "the optional CMD14 pattern CRC was not ignored");
		check(bus.test_result == GTA4L_EMMC_OK &&
		    bus.test_word == 0x000000A5u,
		    "the ignored CMD14 CRC lost the 4-bit pattern");
		check(host.bus_test_ignored_crc == 1u,
		    "the tolerated CMD14 CRC was not recorded");
		check(sim.cmd19_count == 1u && sim.cmd14_count == 1u,
		    "verified CMD14 CRC command counts mismatch");
	} else if (scenario_is(scenario, "bus-test-tolerate-timeout")) {
		memset(&bus, 0, sizeof(bus));
		host.bus_test_tolerate_write_timeout = 1u;
		result = gta4l_emmc_set_bus_width(&host, 4u, &bus);
		check(result == GTA4L_EMMC_OK, "4-bit setup switch failed");
		result = gta4l_emmc_bus_test_verified(&host, 4u, &bus);
		check(result == GTA4L_EMMC_OK,
		    "the expected CMD19 write timeout was not tolerated");
		check(bus.write_result == GTA4L_EMMC_ERR_DATA_TIMEOUT,
		    "the tolerated CMD19 timeout was not recorded");
		check(bus.reset_result == GTA4L_EMMC_OK,
		    "the tolerated timeout did not clear the data circuit");
		check(bus.test_result == GTA4L_EMMC_OK &&
		    bus.test_word == 0x000000A5u &&
		    bus.test_expected == 0x000000A5u,
		    "the tolerated CMD19 timeout lost the CMD14 pattern");
		check(sim.cmd19_count == 1u && sim.cmd14_count == 1u,
		    "the tolerated CMD19 timeout did not reach CMD14");
	} else if (scenario_is(scenario, "bus-test-tolerate-inhibit")) {
		memset(&bus, 0, sizeof(bus));
		host.bus_test_tolerate_write_timeout = 1u;
		result = gta4l_emmc_set_bus_width(&host, 4u, &bus);
		check(result == GTA4L_EMMC_OK, "4-bit setup switch failed");
		result = gta4l_emmc_bus_test_verified(&host, 4u, &bus);
		check(result == GTA4L_EMMC_ERR_INHIBIT,
		    "a surviving DAT inhibit was not reported");
		check(bus.write_result == GTA4L_EMMC_ERR_DATA_TIMEOUT &&
		    bus.reset_result == GTA4L_EMMC_ERR_INHIBIT,
		    "the failed reset was not recorded");
		check(bus.test_result == GTA4L_EMMC_ERR_INHIBIT,
		    "the failed reset result field mismatch");
		check(sim.cmd19_count == 1u && sim.cmd14_count == 0u,
		    "the failed reset still issued CMD14");
	} else if (scenario_is(scenario, "bus-test-tolerate-write-crc")) {
		memset(&bus, 0, sizeof(bus));
		host.bus_test_tolerate_write_timeout = 1u;
		result = gta4l_emmc_set_bus_width(&host, 4u, &bus);
		check(result == GTA4L_EMMC_OK, "4-bit setup switch failed");
		result = gta4l_emmc_bus_test_verified(&host, 4u, &bus);
		check(result == GTA4L_EMMC_ERR_DATA_CRC,
		    "a non-timeout CMD19 error was tolerated");
		check(bus.write_result == GTA4L_EMMC_ERR_DATA_CRC &&
		    bus.reset_result == GTA4L_EMMC_OK,
		    "the refused write error was mishandled");
		check(sim.cmd19_count == 1u && sim.cmd14_count == 0u,
		    "a non-timeout CMD19 error still issued CMD14");
	} else if (scenario_is(scenario, "bus-test-read-status")) {
		result = gta4l_emmc_set_bus_width(&host, 4u, &bus);
		check(result == GTA4L_EMMC_OK, "4-bit setup switch failed");
		result = gta4l_emmc_bus_test(&host, 4u, &bus);
		check(result == GTA4L_EMMC_ERR_CARD_STATUS,
		    "CMD14 card status was not reported");
		check(bus.test_result == GTA4L_EMMC_ERR_CARD_STATUS,
		    "CMD14 status result field mismatch");
		check(sim.cmd19_count == 1u && sim.cmd14_count == 1u,
		    "CMD14 status command counts mismatch");
	} else if (scenario_is(scenario, "bus-test-mismatch-4")) {
		result = gta4l_emmc_set_bus_width(&host, 4u, &bus);
		check(result == GTA4L_EMMC_OK, "4-bit setup switch failed");
		result = gta4l_emmc_bus_test(&host, 4u, &bus);
		check(result == GTA4L_EMMC_ERR_BUS_TEST,
		    "4-bit pattern mismatch was not reported");
		check(bus.test_result == GTA4L_EMMC_ERR_BUS_TEST,
		    "4-bit mismatch result field mismatch");
		check(bus.test_word == 0x000000A4u &&
		    bus.test_expected == 0x000000A5u,
		    "4-bit failing word was not bound exactly");
	} else if (scenario_is(scenario, "bus-test-mismatch-8")) {
		result = gta4l_emmc_set_bus_width(&host, 8u, &bus);
		check(result == GTA4L_EMMC_OK, "8-bit setup switch failed");
		result = gta4l_emmc_bus_test(&host, 8u, &bus);
		check(result == GTA4L_EMMC_ERR_BUS_TEST,
		    "8-bit pattern mismatch was not reported");
		check(bus.test_result == GTA4L_EMMC_ERR_BUS_TEST,
		    "8-bit mismatch result field mismatch");
		check(bus.test_word == 0x000054AAu &&
		    bus.test_expected == 0x000055AAu,
		    "8-bit failing word was not bound exactly");
	} else if (scenario_is(scenario, "bus-test-mismatch-1")) {
		result = gta4l_emmc_bus_test(&host, 1u, &bus);
		check(result == GTA4L_EMMC_ERR_BUS_TEST,
		    "1-bit pattern mismatch was not reported");
		check(bus.test_result == GTA4L_EMMC_ERR_BUS_TEST,
		    "1-bit mismatch result field mismatch");
		check(bus.test_word == 0x000000C0u &&
		    bus.test_expected == 0x00000040u,
		    "1-bit failing word was not bound exactly");
		check(sim.cmd19_count == 1u && sim.cmd14_count == 1u,
		    "1-bit mismatch command counts mismatch");
	} else if (scenario_is(scenario, "bus-reset-pass")) {
		memset(&bus_reset, 0, sizeof(bus_reset));
		result = gta4l_emmc_bus_test_reset(&host, 1u, &bus_reset);
		check(result == GTA4L_EMMC_OK,
		    "rung-1 reset pass was not reported as OK");
		check(bus_reset.requested == 1u &&
		    bus_reset.host_control == 0u,
		    "rung-1 reset pass lost the width or HOST_CONTROL");
		check(bus_reset.write_result == GTA4L_EMMC_ERR_DATA_TIMEOUT,
		    "rung-1 reset pass lost the write-phase timeout");
		check(bus_reset.write_error == 0u &&
		    bus_reset.write_normal ==
		    (GTA4L_EMMC_INT_CC | SIM_INT_BWR),
		    "rung-1 reset pass lost CC + BufferWriteReady");
		check((bus_reset.write_present &
		    GTA4L_EMMC_PRESENT_DAT_INHIBIT) != 0u,
		    "rung-1 reset pass lost the write-phase data inhibit");
		check(bus_reset.reset_result == GTA4L_EMMC_OK &&
		    bus_reset.reset_written == GTA4L_EMMC_RESET_DATA &&
		    bus_reset.reset_readback == 0u &&
		    bus_reset.reset_iterations == 1u,
		    "rung-1 reset pass lost the self-clearing data reset");
		check((bus_reset.post_present &
		    GTA4L_EMMC_PRESENT_DAT_INHIBIT) == 0u &&
		    bus_reset.dat_inhibit == 0u,
		    "rung-1 reset pass kept DAT_INHIBIT after the reset");
		check(bus_reset.test_result == GTA4L_EMMC_OK &&
		    bus_reset.test_word == 0x00000040u &&
		    bus_reset.test_expected == 0x00000040u,
		    "rung-1 reset pass lost the matching CMD14 word");
		check(sim.cmd19_count == 1u && sim.cmd14_count == 1u,
		    "rung-1 reset pass command counts mismatch");
		check(sim.bus_test_dat_inhibit == 0,
		    "rung-1 reset pass left the simulated data inhibit set");
	} else if (scenario_is(scenario, "bus-reset-mismatch")) {
		memset(&bus_reset, 0, sizeof(bus_reset));
		result = gta4l_emmc_bus_test_reset(&host, 1u, &bus_reset);
		check(result == GTA4L_EMMC_ERR_BUS_TEST,
		    "rung-1 CMD14 mismatch was not reported");
		check(bus_reset.test_result == GTA4L_EMMC_ERR_BUS_TEST &&
		    bus_reset.test_word == 0x000000C0u &&
		    bus_reset.test_expected == 0x00000040u,
		    "rung-1 CMD14 mismatch word was not bound exactly");
		check(bus_reset.write_result == GTA4L_EMMC_ERR_DATA_TIMEOUT,
		    "rung-1 CMD14 mismatch lost the write-phase timeout");
		check(bus_reset.reset_result == GTA4L_EMMC_OK,
		    "rung-1 CMD14 mismatch lost the clean reset");
		check(sim.cmd19_count == 1u && sim.cmd14_count == 1u,
		    "rung-1 CMD14 mismatch command counts mismatch");
	} else if (scenario_is(scenario, "bus-reset-read-timeout")) {
		memset(&bus_reset, 0, sizeof(bus_reset));
		result = gta4l_emmc_bus_test_reset(&host, 1u, &bus_reset);
		check(result == GTA4L_EMMC_ERR_DATA_TIMEOUT,
		    "rung-1 CMD14 timeout was not reported");
		check(bus_reset.test_result == GTA4L_EMMC_ERR_DATA_TIMEOUT,
		    "rung-1 CMD14 timeout result field mismatch");
		check(bus_reset.reset_result == GTA4L_EMMC_OK &&
		    bus_reset.write_result == GTA4L_EMMC_ERR_DATA_TIMEOUT,
		    "rung-1 CMD14 timeout lost the write/reset evidence");
		check(sim.cmd19_count == 1u && sim.cmd14_count == 1u,
		    "rung-1 CMD14 timeout command counts mismatch");
		check(host.fail_valid == 1 &&
		    host.fail_index == GTA4L_EMMC_CMD19,
		    "rung-1 CMD14 timeout replaced the first failure");
	} else if (scenario_is(scenario, "bus-reset-read-crc")) {
		memset(&bus_reset, 0, sizeof(bus_reset));
		result = gta4l_emmc_bus_test_reset(&host, 1u, &bus_reset);
		check(result == GTA4L_EMMC_OK,
		    "the optional CMD14 pattern CRC was not ignored");
		check(bus_reset.test_result == GTA4L_EMMC_OK &&
		    bus_reset.test_word == 0x00000040u,
		    "ignored CMD14 CRC lost the pattern result");
		check(host.bus_test_ignored_crc == 1u,
		    "the tolerated CMD14 CRC was not recorded");
		check(sim.cmd19_count == 1u && sim.cmd14_count == 1u,
		    "rung-1 CMD14 CRC command counts mismatch");
	} else if (scenario_is(scenario, "bus-reset-read-status")) {
		memset(&bus_reset, 0, sizeof(bus_reset));
		result = gta4l_emmc_bus_test_reset(&host, 1u, &bus_reset);
		check(result == GTA4L_EMMC_ERR_CARD_STATUS,
		    "rung-1 CMD14 card status was not reported");
		check(bus_reset.test_result == GTA4L_EMMC_ERR_CARD_STATUS,
		    "rung-1 CMD14 status result field mismatch");
		check(sim.cmd19_count == 1u && sim.cmd14_count == 1u,
		    "rung-1 CMD14 status command counts mismatch");
	} else if (scenario_is(scenario, "bus-reset-reset-stuck")) {
		memset(&bus_reset, 0, sizeof(bus_reset));
		result = gta4l_emmc_bus_test_reset(&host, 1u, &bus_reset);
		check(result == GTA4L_EMMC_ERR_RESET,
		    "stuck data reset was not reported");
		check(bus_reset.reset_result == GTA4L_EMMC_ERR_RESET &&
		    bus_reset.reset_readback == GTA4L_EMMC_RESET_DATA &&
		    bus_reset.reset_iterations ==
		    (GTA4L_EMMC_RESET_TIMEOUT_US /
		    GTA4L_EMMC_POLL_STEP_US),
		    "stuck data reset lost its poll evidence");
		check(sim.cmd14_count == 0u,
		    "stuck data reset still issued CMD14");
	} else if (scenario_is(scenario, "bus-reset-inhibit")) {
		memset(&bus_reset, 0, sizeof(bus_reset));
		result = gta4l_emmc_bus_test_reset(&host, 1u, &bus_reset);
		check(result == GTA4L_EMMC_ERR_INHIBIT,
		    "surviving data inhibit was not reported");
		check(bus_reset.reset_result == GTA4L_EMMC_OK &&
		    bus_reset.dat_inhibit ==
		    GTA4L_EMMC_PRESENT_DAT_INHIBIT &&
		    bus_reset.test_result == GTA4L_EMMC_ERR_INHIBIT,
		    "surviving data inhibit lost its post-reset evidence");
		check(sim.cmd14_count == 0u,
		    "surviving data inhibit still issued CMD14");
	} else if (scenario_is(scenario, "bus-reset-write-crc")) {
		memset(&bus_reset, 0, sizeof(bus_reset));
		result = gta4l_emmc_bus_test_reset(&host, 1u, &bus_reset);
		check(result == GTA4L_EMMC_ERR_BUS_TEST,
		    "rung-1 write CRC did not leave the CMD14 verdict");
		check(bus_reset.write_result == GTA4L_EMMC_ERR_DATA_CRC &&
		    (bus_reset.write_error &
		    GTA4L_EMMC_INT_ERR_DATA_CRC) != 0u,
		    "rung-1 write CRC lost the terminal write tuple");
		check(bus_reset.reset_result == GTA4L_EMMC_OK,
		    "rung-1 write CRC did not run the clean reset");
		check(sim.cmd19_count == 1u && sim.cmd14_count == 1u,
		    "rung-1 write CRC command counts mismatch");
	} else if (scenario_is(scenario, "bus-reset-normal")) {
		memset(&bus_reset, 0, sizeof(bus_reset));
		result = gta4l_emmc_bus_test_reset(&host, 1u, &bus_reset);
		check(result == GTA4L_EMMC_OK,
		    "rung-1 non-wedge write did not pass");
		check(bus_reset.write_result == GTA4L_EMMC_OK,
		    "rung-1 non-wedge write was reported as a timeout");
		check(bus_reset.reset_result == GTA4L_EMMC_OK &&
		    bus_reset.test_result == GTA4L_EMMC_OK,
		    "rung-1 non-wedge write lost the reset or test result");
		check(sim.cmd19_count == 1u && sim.cmd14_count == 1u,
		    "rung-1 non-wedge write command counts mismatch");
	} else if (scenario_is(scenario, "bus-reset-width")) {
		memset(&bus_reset, 0, sizeof(bus_reset));
		result = gta4l_emmc_bus_test_reset(&host, 4u, &bus_reset);
		check(result == GTA4L_EMMC_ERR_BUS_WIDTH,
		    "rung-1 reset ran at a width the card and host do not "
		    "share");
		check(sim.cmd19_count == 0u && sim.cmd14_count == 0u,
		    "width-mismatched rung-1 reset issued a command");
	} else if (scenario_is(scenario, "bus-reset-arg")) {
		memset(&bus_reset, 0, sizeof(bus_reset));
		result = gta4l_emmc_bus_test_reset(&host, 2u, &bus_reset);
		check(result == GTA4L_EMMC_ERR_ARG,
		    "rung-1 reset accepted an invalid width");
		check(sim.cmd19_count == 0u && sim.cmd14_count == 0u,
		    "invalid-width rung-1 reset issued a command");
	} else if (scenario_is(scenario, "bus-reset-without-init")) {
		struct gta4l_emmc_host blank;
		struct gta4l_emmc_bus_reset_result blank_reset;

		memset(&blank, 0, sizeof(blank));
		memset(&blank_reset, 0, sizeof(blank_reset));
		blank.ops = &sim_ops;
		blank.context = &sim;
		result = gta4l_emmc_bus_test_reset(&blank, 1u,
		    &blank_reset);
		check(result == GTA4L_EMMC_ERR_ARG,
		    "uninitialized host accepted a rung-1 reset");
		check(sim.cmd19_count == 0u && sim.cmd14_count == 0u,
		    "uninitialized host issued a rung-1 command");
	} else if (scenario_is(scenario, "post-drain-clean")) {
		memset(&drain, 0, sizeof(drain));
		result = gta4l_emmc_post_write_drain(&host, &drain);
		check(result == GTA4L_EMMC_OK,
		    "post-write drain did not complete");
		check(drain.stop_result == GTA4L_EMMC_OK &&
		    drain.stop_response == 0x00000900u &&
		    drain.stop_error == 0u &&
		    drain.stop_normal ==
		    (GTA4L_EMMC_INT_CC | GTA4L_EMMC_INT_TC),
		    "clean CMD12 sample mismatch");
		check((drain.stop_present &
		    (GTA4L_EMMC_PRESENT_CMD_INHIBIT |
		    GTA4L_EMMC_PRESENT_DAT_INHIBIT)) == 0u,
		    "clean CMD12 sample kept an inhibit bit");
		check(drain.status_attempted == 1 &&
		    drain.status_result == GTA4L_EMMC_OK &&
		    drain.status_response == 0x00000900u &&
		    drain.status_error == 0u &&
		    drain.status_normal == GTA4L_EMMC_INT_CC,
		    "clean CMD13 sample mismatch");
		check((drain.status_present &
		    (GTA4L_EMMC_PRESENT_CMD_INHIBIT |
		    GTA4L_EMMC_PRESENT_DAT_INHIBIT)) == 0u,
		    "clean CMD13 sample kept an inhibit bit");
		check(host.card_status == 0x00000900u,
		    "clean drain did not update the card status");
		check(sim.mb_stop_count == 1,
		    "clean drain did not issue exactly one CMD12");
		check(sim.command_error == 0,
		    "clean drain used a wrong command encoding");
	} else if (scenario_is(scenario, "post-drain-cmd12-silent")) {
		memset(&drain, 0, sizeof(drain));
		result = gta4l_emmc_post_write_drain(&host, &drain);
		check(result == GTA4L_EMMC_ERR_CMD_TIMEOUT,
		    "silent CMD12 was not reported as a timeout");
		check(drain.stop_result == GTA4L_EMMC_ERR_CMD_TIMEOUT &&
		    drain.stop_response == 0u &&
		    drain.stop_error == 0u &&
		    drain.stop_normal == GTA4L_EMMC_INT_TC,
		    "silent CMD12 terminal tuple mismatch");
		check(drain.status_attempted == 0 &&
		    drain.status_result == GTA4L_EMMC_ERR_UNSUPPORTED,
		    "silent CMD12 still issued CMD13");
		check(sim.mb_stop_count == 1,
		    "silent CMD12 did not issue exactly one stop");
		check(sim.command_error == 0,
		    "silent CMD12 used a wrong command encoding");
	} else if (scenario_is(scenario, "post-drain-cmd13-crc")) {
		sim.cmd_crc_index = GTA4L_EMMC_CMD13;
		memset(&drain, 0, sizeof(drain));
		result = gta4l_emmc_post_write_drain(&host, &drain);
		check(result == GTA4L_EMMC_ERR_CMD_CRC,
		    "CMD13 CRC was not reported");
		check(drain.stop_result == GTA4L_EMMC_OK &&
		    drain.stop_response == 0x00000900u,
		    "CMD13 CRC lost the completed stop");
		check(drain.status_attempted == 1 &&
		    drain.status_result == GTA4L_EMMC_ERR_CMD_CRC &&
		    (drain.status_error &
		    GTA4L_EMMC_INT_ERR_CMD_CRC) != 0u &&
		    drain.status_response == 0u,
		    "CMD13 CRC terminal tuple mismatch");
		check(host.card_status == 0x00000900u,
		    "CMD13 CRC overwrote the card status");
		check(sim.mb_stop_count == 1,
		    "CMD13 CRC did not issue exactly one stop");
	} else if (scenario_is(scenario, "post-drain-inhibit-exempt")) {
		/* The command line is free while DAT_INHIBIT is held: the
		 * forced stop must still be issued, exactly as SDHCI allows. */
		sim.bus_test_dat_inhibit = 1;
		memset(&drain, 0, sizeof(drain));
		result = gta4l_emmc_post_write_drain(&host, &drain);
		check(result == GTA4L_EMMC_OK,
		    "CMD12 was refused on a data inhibit");
		check(drain.stop_result == GTA4L_EMMC_OK &&
		    drain.stop_response == 0x00000900u,
		    "data-inhibit stop did not complete");
		check(drain.status_result == GTA4L_EMMC_OK &&
		    drain.status_response == 0x00000900u,
		    "data-inhibit status did not complete");
		check(sim.bus_test_dat_inhibit == 0,
		    "the stop completion did not release the data inhibit");
		check(sim.mb_stop_count == 1,
		    "the data-inhibit case issued no stop");
	} else if (scenario_is(scenario, "post-drain-without-init")) {
		struct gta4l_emmc_host blank;
		struct gta4l_emmc_post_write_drain_result blank_drain;

		memset(&blank, 0, sizeof(blank));
		memset(&blank_drain, 0, sizeof(blank_drain));
		blank.ops = &sim_ops;
		blank.context = &sim;
		result = gta4l_emmc_post_write_drain(&blank, &blank_drain);
		check(result == GTA4L_EMMC_ERR_ARG,
		    "uninitialized host accepted a post-write drain");
		check(sim.mb_stop_count == 0,
		    "uninitialized host issued a drain command");
	} else if (scenario_is(scenario, "bus-reset-drain-pass")) {
		memset(&bus_reset, 0, sizeof(bus_reset));
		memset(&drain, 0, sizeof(drain));
		result = gta4l_emmc_bus_test_reset_drain(&host, 1u,
		    &bus_reset, &drain);
		check(result == GTA4L_EMMC_OK,
		    "rung-2 reset plus drain did not pass");
		check(bus_reset.write_result == GTA4L_EMMC_ERR_DATA_TIMEOUT &&
		    bus_reset.reset_result == GTA4L_EMMC_OK &&
		    bus_reset.dat_inhibit == 0u &&
		    bus_reset.test_result == GTA4L_EMMC_OK &&
		    bus_reset.test_word == 0x00000040u,
		    "rung-2 reset sample mismatch");
		check(drain.stop_result == GTA4L_EMMC_OK &&
		    drain.stop_response == 0x00000900u &&
		    drain.status_attempted == 1 &&
		    drain.status_result == GTA4L_EMMC_OK &&
		    drain.status_response == 0x00000900u,
		    "rung-2 drain sample mismatch");
		check(sim.cmd19_count == 1u && sim.cmd14_count == 1u &&
		    sim.mb_stop_count == 1,
		    "rung-2 reset plus drain command counts mismatch");
	} else if (scenario_is(scenario, "bus-reset-drain-cmd12-silent")) {
		memset(&bus_reset, 0, sizeof(bus_reset));
		memset(&drain, 0, sizeof(drain));
		result = gta4l_emmc_bus_test_reset_drain(&host, 1u,
		    &bus_reset, &drain);
		check(result == GTA4L_EMMC_OK,
		    "a record-only silent drain changed the rung-1 verdict");
		check(bus_reset.reset_result == GTA4L_EMMC_OK &&
		    bus_reset.test_result == GTA4L_EMMC_OK,
		    "silent drain lost the reset or CMD14 result");
		check(drain.stop_result == GTA4L_EMMC_ERR_CMD_TIMEOUT &&
		    drain.status_attempted == 0 &&
		    drain.status_result == GTA4L_EMMC_ERR_UNSUPPORTED,
		    "silent drain sample mismatch");
		check(sim.cmd19_count == 1u && sim.cmd14_count == 1u &&
		    sim.mb_stop_count == 1,
		    "silent drain command counts mismatch");
	} else if (scenario_is(scenario, "bus-reset-drain-inhibit")) {
		memset(&bus_reset, 0, sizeof(bus_reset));
		memset(&drain, 0, sizeof(drain));
		result = gta4l_emmc_bus_test_reset_drain(&host, 1u,
		    &bus_reset, &drain);
		check(result == GTA4L_EMMC_ERR_INHIBIT,
		    "surviving data inhibit did not stop the rung-2 helper");
		check(bus_reset.reset_result == GTA4L_EMMC_OK &&
		    bus_reset.dat_inhibit ==
		    GTA4L_EMMC_PRESENT_DAT_INHIBIT,
		    "surviving data inhibit lost its post-reset evidence");
		check(drain.stop_result == 0 &&
		    drain.status_attempted == 0,
		    "surviving data inhibit still ran the drain");
		check(sim.mb_stop_count == 0 && sim.cmd14_count == 0u,
		    "surviving data inhibit issued a drain or CMD14");
	} else if (scenario_is(scenario, "bus-test-1bit-width")) {
		host.bus_width = 1u;
		result = gta4l_emmc_bus_test(&host, 1u, &bus);
		check(result == GTA4L_EMMC_ERR_BUS_WIDTH,
		    "1-bit test ran with a 4-bit card width");
		check(sim.cmd19_count == 0u,
		    "1-bit width-mismatched test issued CMD19");
	} else if (scenario_is(scenario, "bus-test-width")) {
		result = gta4l_emmc_set_bus_width(&host, 4u, &bus);
		check(result == GTA4L_EMMC_OK, "4-bit setup switch failed");
		result = gta4l_emmc_bus_test(&host, 8u, &bus);
		check(result == GTA4L_EMMC_ERR_BUS_WIDTH,
		    "bus test ran at a width the card and host do not share");
		check(sim.cmd19_count == 0u,
		    "width-mismatched bus test issued CMD19");
	} else if (scenario_is(scenario, "bus-test-1bit")) {
		result = gta4l_emmc_bus_test(&host, 1u, &bus);
		check(result == GTA4L_EMMC_OK,
		    "one-bit bus test failed");
		check(bus.test_word == 0x00000040u &&
		    bus.test_expected == 0x00000040u,
		    "1-bit bus-test pattern is not 0x80");
		check(bus.requested == 1u && bus.switched == 0u,
		    "one-bit bus-test width was not recorded");
		check(sim.cmd19_count == 1u && sim.cmd14_count == 1u,
		    "one-bit bus test did not complete CMD19/CMD14");
	} else if (scenario_is(scenario, "hs-timing-enter")) {
		result = gta4l_emmc_set_hs_timing(&host, 1u, &hs);
		check(result == GTA4L_EMMC_OK, "HS enter failed");
		check(hs.timing == 1u && hs.hs_before == 0u &&
		    hs.hs_after == 1u,
		    "HS enter byte-185 readback mismatch");
		check(hs.switch_status == 0x00000900u,
		    "HS enter CMD6 R1 mismatch");
		check(hs.switch_result == GTA4L_EMMC_OK &&
		    hs.clock_result == GTA4L_EMMC_OK,
		    "HS enter recorded a failure");
		check(sim.cmd6_count == 1u &&
		    sim.cmd6_argument == 0x03B90101u,
		    "HS enter CMD6 argument mismatch");
		check(sim.cmd_issue_time_us[GTA4L_EMMC_CMD13] -
		    sim.cmd_issue_time_us[GTA4L_EMMC_CMD6] >=
		    GTA4L_EMMC_CMD6_SETTLE_US,
		    "HS enter did not settle CMD6 before the busy check");
		check(sim.ext_csd[SIM_HS_TIMING_OFF] == 1u,
		    "HS enter did not update byte 185");
		check(sim.gcc[SIM_GCC_APPS_CFG / 4u] ==
		    GTA4L_EMMC_RCG_50M_CFG,
		    "HS enter left the 400 kHz RCG");
		check(sim.gcc[SIM_GCC_APPS_M / 4u] == 0u &&
		    sim.gcc[SIM_GCC_APPS_N / 4u] == 0u &&
		    sim.gcc[SIM_GCC_APPS_D / 4u] == 0u,
		    "HS enter RCG MND mismatch");
		check(hs.rcg_after == GTA4L_EMMC_RCG_50M_CFG,
		    "HS enter result RCG mismatch");
		check((hs.clock & (GTA4L_EMMC_CLOCK_INT_EN |
		    GTA4L_EMMC_CLOCK_INT_STABLE |
		    GTA4L_EMMC_CLOCK_CARD_EN)) ==
		    (GTA4L_EMMC_CLOCK_INT_EN |
		    GTA4L_EMMC_CLOCK_INT_STABLE |
		    GTA4L_EMMC_CLOCK_CARD_EN),
		    "HS enter clock is not enabled and stable");
		check(host.last_step == GTA4L_EMMC_STEP_HS_CLOCK,
		    "HS enter did not advance the step");
		result = gta4l_emmc_set_hs_timing(&host, 0u, &hs);
		check(result == GTA4L_EMMC_OK, "HS leave failed");
		check(hs.timing == 0u && hs.hs_before == 1u &&
		    hs.hs_after == 0u,
		    "HS leave byte-185 readback mismatch");
		check(sim.cmd6_count == 2u &&
		    sim.cmd6_argument == 0x03B90001u,
		    "HS leave CMD6 argument mismatch");
		check(hs.rcg_before == GTA4L_EMMC_RCG_50M_CFG,
		    "HS leave did not record the HS RCG");
		check(sim.gcc[SIM_GCC_APPS_CFG / 4u] ==
		    GTA4L_EMMC_RCG_400K_CFG,
		    "HS leave did not restore the 400 kHz RCG");
		check(sim.gcc[SIM_GCC_APPS_M / 4u] ==
		    GTA4L_EMMC_RCG_400K_M &&
		    sim.gcc[SIM_GCC_APPS_N / 4u] ==
		    GTA4L_EMMC_RCG_400K_N &&
		    sim.gcc[SIM_GCC_APPS_D / 4u] ==
		    GTA4L_EMMC_RCG_400K_D,
		    "HS leave RCG MND mismatch");
		check(sim.ext_csd[SIM_HS_TIMING_OFF] == 0u,
		    "HS leave did not clear byte 185");
		check(host.last_step == GTA4L_EMMC_STEP_HS_TIMING,
		    "HS leave step mismatch");
	} else if (scenario_is(scenario, "hs-timing-stuck")) {
		result = gta4l_emmc_set_hs_timing(&host, 1u, &hs);
		check(result == GTA4L_EMMC_ERR_TIMING,
		    "stuck HS_TIMING readback was not reported");
		check(hs.hs_before == 0u && hs.hs_after == 0u,
		    "stuck HS readback values mismatch");
		check(hs.switch_result == GTA4L_EMMC_ERR_TIMING &&
		    hs.clock_result == GTA4L_EMMC_OK,
		    "stuck HS result fields mismatch");
		check(sim.cmd6_count == 1u,
		    "stuck HS did not issue one CMD6");
		check(sim.gcc[SIM_GCC_APPS_CFG / 4u] ==
		    GTA4L_EMMC_RCG_400K_CFG,
		    "stuck HS ramped the clock anyway");
		check(host.last_step == GTA4L_EMMC_STEP_READY,
		    "stuck HS advanced the step");
	} else if (scenario_is(scenario, "hs-timing-cmd6-error")) {
		result = gta4l_emmc_set_hs_timing(&host, 1u, &hs);
		check(result == GTA4L_EMMC_ERR_CARD_STATUS,
		    "CMD6 SWITCH_ERROR was not reported");
		check(hs.switch_result == GTA4L_EMMC_ERR_CARD_STATUS,
		    "CMD6 error result field mismatch");
		check(hs.switch_status == 0x00000980u,
		    "CMD6 error R1 was not captured");
		check(sim.cmd6_count == 1u,
		    "failed HS switch did not issue one CMD6");
		check(sim.gcc[SIM_GCC_APPS_CFG / 4u] ==
		    GTA4L_EMMC_RCG_400K_CFG,
		    "CMD6 error ramped the clock");
	} else if (scenario_is(scenario, "hs-timing-clock-busy")) {
		sim.rcg_busy = 1;
		result = gta4l_emmc_set_hs_timing(&host, 1u, &hs);
		check(result == GTA4L_EMMC_ERR_CLOCK,
		    "busy RCG was not reported");
		check(hs.switch_result == GTA4L_EMMC_OK &&
		    hs.clock_result == GTA4L_EMMC_ERR_CLOCK,
		    "busy RCG result fields mismatch");
		check(hs.hs_after == 1u,
		    "busy RCG lost the successful byte-185 readback");
		check(host.last_step == GTA4L_EMMC_STEP_HS_TIMING,
		    "busy RCG advanced the clock step");
		check((sim.sdhci[GTA4L_EMMC_REG_CLOCK_CONTROL] &
		    GTA4L_EMMC_CLOCK_CARD_EN) == 0u,
		    "busy RCG left the card clock enabled");
	} else if (scenario_is(scenario, "hs-timing-arg")) {
		result = gta4l_emmc_set_hs_timing(&host, 2u, &hs);
		check(result == GTA4L_EMMC_ERR_ARG,
		    "invalid HS timing value was accepted");
		check(sim.cmd6_count == 0u,
		    "invalid HS timing value issued a CMD6");
		{
			struct gta4l_emmc_host fresh;

			memset(&fresh, 0, sizeof(fresh));
			fresh.ops = &sim_ops;
			fresh.context = &sim;
			result = gta4l_emmc_set_hs_timing(&fresh, 1u, &hs);
			check(result == GTA4L_EMMC_ERR_ARG,
			    "HS switch ran without init");
			check(sim.cmd6_count == 0u,
			    "uninitialized HS switch issued a CMD6");
		}
	} else if (scenario_is(scenario, "recover-both-clean")) {
		prepare_hs_width(&sim, &host, 4u, ext);
		memset(&both, 0, sizeof(both));
		result = gta4l_emmc_recover_width_and_timing(&host, ext, &both,
		    9500u);
		check(result == GTA4L_EMMC_OK, "combined revert failed");
		check(both.result == GTA4L_EMMC_OK && both.verified == 1u,
		    "combined revert did not verify");
		check(both.hs_after == 0u,
		    "combined revert byte-185 value mismatch");
		check(both.clock_result == GTA4L_EMMC_OK &&
		    both.hs_result == GTA4L_EMMC_OK &&
		    both.width_result == GTA4L_EMMC_OK,
		    "combined revert recorded a failure");
		check(both.cmd6_attempts == 2u,
		    "combined revert CMD6 count mismatch");
		check((both.host_after &
		    (GTA4L_EMMC_HOST_CONTROL_4BIT |
		    GTA4L_EMMC_HOST_CONTROL_8BIT)) == 0u,
		    "combined revert left a host width bit");
		check(host.bus_width == GTA4L_EMMC_EXT_CSD_BUS_WIDTH_1,
		    "combined revert card width field mismatch");
		check(host.last_step == GTA4L_EMMC_STEP_BUS_WIDTH,
		    "combined revert step mismatch");
		check(sim.ext_csd[SIM_HS_TIMING_OFF] == 0u &&
		    sim.ext_csd[SIM_BUS_WIDTH_OFF] == 0u,
		    "combined revert card bytes mismatch");
		check(sim.gcc[SIM_GCC_APPS_CFG / 4u] ==
		    GTA4L_EMMC_RCG_400K_CFG,
		    "combined revert left the 50 MHz RCG");
		check(sim.cmd6_count == 4u,
		    "combined revert issue count mismatch");
	} else if (scenario_is(scenario, "recover-both-8bit")) {
		prepare_hs_width(&sim, &host, 8u, ext);
		memset(&both, 0, sizeof(both));
		result = gta4l_emmc_recover_width_and_timing(&host, ext, &both,
		    9500u);
		check(result == GTA4L_EMMC_OK,
		    "combined revert from 8-bit failed");
		check(both.verified == 1u &&
		    (both.host_before & GTA4L_EMMC_HOST_CONTROL_8BIT) != 0u &&
		    (both.host_after &
		    (GTA4L_EMMC_HOST_CONTROL_4BIT |
		    GTA4L_EMMC_HOST_CONTROL_8BIT)) == 0u,
		    "combined 8-bit host width fields mismatch");
		check(sim.ext_csd[SIM_BUS_WIDTH_OFF] == 0u &&
		    sim.ext_csd[SIM_HS_TIMING_OFF] == 0u,
		    "combined 8-bit card bytes mismatch");
	} else if (scenario_is(scenario, "recover-both-clock-busy")) {
		prepare_hs_width(&sim, &host, 4u, ext);
		sim.rcg_busy = 1;
		memset(&both, 0, sizeof(both));
		result = gta4l_emmc_recover_width_and_timing(&host, ext, &both,
		    9500u);
		check(result == GTA4L_EMMC_ERR_CLOCK,
		    "busy revert clock was not reported");
		check(both.clock_result == GTA4L_EMMC_ERR_CLOCK &&
		    both.result == GTA4L_EMMC_ERR_CLOCK &&
		    both.cmd6_attempts == 0u,
		    "busy revert issued a CMD6");
		check(sim.ext_csd[SIM_HS_TIMING_OFF] == 1u &&
		    sim.ext_csd[SIM_BUS_WIDTH_OFF] == 1u,
		    "busy revert changed a card byte");
		check((sim.sdhci[GTA4L_EMMC_REG_HOST_CONTROL] &
		    (SIM_HOST_CONTROL_4BIT | SIM_HOST_CONTROL_8BIT)) ==
		    SIM_HOST_CONTROL_4BIT,
		    "busy revert changed the host width");
	} else if (scenario_is(scenario, "recover-both-hs-stuck")) {
		prepare_hs_width(&sim, &host, 4u, ext);
		sim.hs_timing_stuck = 1;
		memset(&both, 0, sizeof(both));
		result = gta4l_emmc_recover_width_and_timing(&host, ext, &both,
		    9500u);
		check(result == GTA4L_EMMC_ERR_TIMING,
		    "stuck HS revert was not reported");
		check(both.hs_result == GTA4L_EMMC_OK &&
		    both.width_result == GTA4L_EMMC_OK &&
		    both.result == GTA4L_EMMC_ERR_TIMING &&
		    both.verified == 0u &&
		    both.hs_after == 1u,
		    "stuck HS revert fields mismatch");
		check(sim.ext_csd[SIM_BUS_WIDTH_OFF] == 0u &&
		    (sim.sdhci[GTA4L_EMMC_REG_HOST_CONTROL] &
		    (SIM_HOST_CONTROL_4BIT | SIM_HOST_CONTROL_8BIT)) == 0u,
		    "stuck HS revert did not clear the width");
	} else if (scenario_is(scenario, "recover-both-cmd6-error")) {
		prepare_hs_width(&sim, &host, 4u, ext);
		sim.bus_width_switch_error = 1;
		memset(&both, 0, sizeof(both));
		result = gta4l_emmc_recover_width_and_timing(&host, ext, &both,
		    9500u);
		check(result == GTA4L_EMMC_ERR_CARD_STATUS,
		    "HS CMD6 error was not reported");
		check(both.hs_result == GTA4L_EMMC_ERR_CARD_STATUS &&
		    both.result == GTA4L_EMMC_ERR_CARD_STATUS &&
		    both.width_result == 0 &&
		    both.cmd6_attempts == 1u,
		    "HS CMD6 error fields mismatch");
		check(sim.ext_csd[SIM_HS_TIMING_OFF] == 1u &&
		    (sim.sdhci[GTA4L_EMMC_REG_HOST_CONTROL] &
		    (SIM_HOST_CONTROL_4BIT | SIM_HOST_CONTROL_8BIT)) ==
		    SIM_HOST_CONTROL_4BIT,
		    "HS CMD6 error changed the width state");
	} else if (scenario_is(scenario, "recover-both-width-error")) {
		prepare_hs_width(&sim, &host, 4u, ext);
		sim.recover_width_switch_error = 1;
		memset(&both, 0, sizeof(both));
		result = gta4l_emmc_recover_width_and_timing(&host, ext, &both,
		    9500u);
		check(result == GTA4L_EMMC_ERR_CARD_STATUS,
		    "width CMD6 error was not reported");
		check(both.hs_result == GTA4L_EMMC_OK &&
		    both.width_result == GTA4L_EMMC_ERR_CARD_STATUS &&
		    both.result == GTA4L_EMMC_ERR_CARD_STATUS &&
		    both.cmd6_attempts == 2u,
		    "width CMD6 error fields mismatch");
		check(sim.ext_csd[SIM_HS_TIMING_OFF] == 0u &&
		    sim.ext_csd[SIM_BUS_WIDTH_OFF] == 1u &&
		    (sim.sdhci[GTA4L_EMMC_REG_HOST_CONTROL] &
		    (SIM_HOST_CONTROL_4BIT | SIM_HOST_CONTROL_8BIT)) ==
		    SIM_HOST_CONTROL_4BIT,
		    "width CMD6 error changed the host width");
	} else if (scenario_is(scenario, "recover-both-properties")) {
		prepare_hs_width(&sim, &host, 4u, ext);
		sim.bus_width_recover_mismatch = 1;
		memset(&both, 0, sizeof(both));
		result = gta4l_emmc_recover_width_and_timing(&host, ext, &both,
		    9500u);
		check(result == GTA4L_EMMC_ERR_WIDTH_RESTORE,
		    "properties mismatch was not reported");
		check(both.hs_after == 0u && both.verified == 0u &&
		    both.result == GTA4L_EMMC_ERR_WIDTH_RESTORE,
		    "properties mismatch fields mismatch");
		check(sim.ext_csd[SIM_BUS_WIDTH_OFF] == 0u &&
		    (sim.sdhci[GTA4L_EMMC_REG_HOST_CONTROL] &
		    (SIM_HOST_CONTROL_4BIT | SIM_HOST_CONTROL_8BIT)) == 0u,
		    "properties mismatch did not reach 1-bit");
	} else if (scenario_is(scenario, "recover-both-inhibit-stuck")) {
		prepare_hs_width(&sim, &host, 4u, ext);
		sim.bus_test_dat_inhibit = 1;
		sim.bus_test_reset_no_inhibit_clear = 1;
		memset(&both, 0, sizeof(both));
		result = gta4l_emmc_recover_width_and_timing(&host, ext, &both,
		    9500u);
		check(result == GTA4L_EMMC_ERR_INHIBIT,
		    "surviving inhibit was not reported");
		check(both.result == GTA4L_EMMC_ERR_INHIBIT &&
		    both.cmd6_attempts == 0u,
		    "surviving inhibit result fields mismatch");
		check(sim.ext_csd[SIM_HS_TIMING_OFF] == 1u &&
		    sim.ext_csd[SIM_BUS_WIDTH_OFF] == 1u,
		    "surviving inhibit changed a card byte");
	} else if (scenario_is(scenario, "recover-both-inhibit-clear")) {
		prepare_hs_width(&sim, &host, 4u, ext);
		sim.bus_test_dat_inhibit = 1;
		memset(&both, 0, sizeof(both));
		result = gta4l_emmc_recover_width_and_timing(&host, ext, &both,
		    9500u);
		check(result == GTA4L_EMMC_OK,
		    "recover after a data inhibit failed");
		check(both.verified == 1u && sim.bus_test_dat_inhibit == 0,
		    "recover did not clear the data inhibit");
		check(sim.ext_csd[SIM_HS_TIMING_OFF] == 0u &&
		    sim.ext_csd[SIM_BUS_WIDTH_OFF] == 0u,
		    "inhibit-clear recover card bytes mismatch");
	} else if (scenario_is(scenario, "recover-both-final-read-timeout")) {
		prepare_hs_width(&sim, &host, 4u, ext);
		sim.recover_final_read_timeout = 1;
		memset(&both, 0, sizeof(both));
		result = gta4l_emmc_recover_width_and_timing(&host, ext, &both,
		    9500u);
		check(result == GTA4L_EMMC_ERR_DATA_TIMEOUT,
		    "final read timeout was not reported");
		check(both.result == GTA4L_EMMC_ERR_DATA_TIMEOUT &&
		    both.verified == 0u,
		    "final read timeout result fields mismatch");
		check((sim.sdhci[GTA4L_EMMC_REG_HOST_CONTROL] &
		    (SIM_HOST_CONTROL_4BIT | SIM_HOST_CONTROL_8BIT)) == 0u,
		    "final read timeout left a host width bit");
	} else if (scenario_is(scenario, "recover-both-no-budget")) {
		prepare_hs_width(&sim, &host, 4u, ext);
		memset(&both, 0, sizeof(both));
		result = gta4l_emmc_recover_width_and_timing(&host, ext, &both,
		    0u);
		check(result == GTA4L_EMMC_OK,
		    "budget-free revert failed");
		check(both.verified == 1u && both.result == GTA4L_EMMC_OK,
		    "budget-free revert did not verify");
		check(both.elapsed_ticks > 0u,
		    "budget-free revert recorded no elapsed ticks");
		check(host.deadline_active == 0u,
		    "budget-free revert left a deadline armed");
		check((both.host_after &
		    (GTA4L_EMMC_HOST_CONTROL_4BIT |
		    GTA4L_EMMC_HOST_CONTROL_8BIT)) == 0u,
		    "budget-free revert left a host width bit");
	} else if (scenario_is(scenario, "recover-deadline-inhibit")) {
		prepare_hs_width(&sim, &host, 4u, ext);
		sim.cmd_inhibit = 1;
		memset(&both, 0, sizeof(both));
		result = gta4l_emmc_recover_width_and_timing(&host, ext, &both,
		    20u);
		check(result == GTA4L_EMMC_ERR_DEADLINE,
		    "deadline expiry was not reported at the command inhibit");
		check(both.result == GTA4L_EMMC_ERR_DEADLINE &&
		    both.hs_result == GTA4L_EMMC_ERR_DEADLINE &&
		    both.cmd6_attempts == 1u,
		    "command-inhibit deadline fields mismatch");
		check(both.elapsed_ticks >= 20000u,
		    "command-inhibit deadline expired early");
		check(host.deadline_active == 0u,
		    "command-inhibit deadline was not cleared");
		check(sim.ext_csd[SIM_HS_TIMING_OFF] == 1u &&
		    sim.ext_csd[SIM_BUS_WIDTH_OFF] == 1u,
		    "command-inhibit deadline changed a card byte");
		check((sim.sdhci[GTA4L_EMMC_REG_HOST_CONTROL] &
		    (SIM_HOST_CONTROL_4BIT | SIM_HOST_CONTROL_8BIT)) ==
		    SIM_HOST_CONTROL_4BIT,
		    "command-inhibit deadline changed the host width");
	} else if (scenario_is(scenario, "recover-deadline-tran")) {
		prepare_hs_width(&sim, &host, 4u, ext);
		sim.cmd13_never_ready = 1;
		memset(&both, 0, sizeof(both));
		result = gta4l_emmc_recover_width_and_timing(&host, ext, &both,
		    3u);
		check(result == GTA4L_EMMC_ERR_DEADLINE,
		    "deadline expiry was not reported in the TRAN poll");
		check(both.result == GTA4L_EMMC_ERR_DEADLINE &&
		    both.hs_result == GTA4L_EMMC_ERR_DEADLINE &&
		    both.cmd6_attempts == 1u,
		    "TRAN deadline fields mismatch");
		check(both.elapsed_ticks >= 3000u,
		    "TRAN deadline expired early");
		check(host.deadline_active == 0u,
		    "TRAN deadline was not cleared");
		check(sim.ext_csd[SIM_HS_TIMING_OFF] == 0u &&
		    sim.ext_csd[SIM_BUS_WIDTH_OFF] == 1u,
		    "TRAN deadline card bytes mismatch");
		check((sim.sdhci[GTA4L_EMMC_REG_HOST_CONTROL] &
		    (SIM_HOST_CONTROL_4BIT | SIM_HOST_CONTROL_8BIT)) ==
		    SIM_HOST_CONTROL_4BIT,
		    "TRAN deadline changed the host width");
	} else if (scenario_is(scenario, "recover-deadline-read")) {
		prepare_hs_width(&sim, &host, 4u, ext);
		sim.recover_final_read_no_brr = 1;
		memset(&both, 0, sizeof(both));
		result = gta4l_emmc_recover_width_and_timing(&host, ext, &both,
		    20u);
		check(result == GTA4L_EMMC_ERR_DEADLINE,
		    "deadline expiry was not reported in the final read");
		check(both.result == GTA4L_EMMC_ERR_DEADLINE &&
		    both.verified == 0u,
		    "final-read deadline fields mismatch");
		check(both.elapsed_ticks >= 20000u,
		    "final-read deadline expired early");
		check(host.deadline_active == 0u,
		    "final-read deadline was not cleared");
		check(sim.ext_csd[SIM_HS_TIMING_OFF] == 0u &&
		    sim.ext_csd[SIM_BUS_WIDTH_OFF] == 0u,
		    "final-read deadline card bytes mismatch");
		check((sim.sdhci[GTA4L_EMMC_REG_HOST_CONTROL] &
		    (SIM_HOST_CONTROL_4BIT | SIM_HOST_CONTROL_8BIT)) == 0u,
		    "final-read deadline left a host width bit");
	} else if (scenario_is(scenario, "recover-deadline-clock")) {
		prepare_hs_width(&sim, &host, 4u, ext);
		sim.rcg_busy = 1;
		memset(&both, 0, sizeof(both));
		result = gta4l_emmc_recover_width_and_timing(&host, ext, &both,
		    20u);
		check(result == GTA4L_EMMC_ERR_DEADLINE,
		    "deadline expiry was not reported in the clock wait");
		check(both.clock_result == GTA4L_EMMC_ERR_DEADLINE &&
		    both.result == GTA4L_EMMC_ERR_DEADLINE &&
		    both.cmd6_attempts == 0u,
		    "clock deadline fields mismatch");
		check(both.elapsed_ticks >= 20000u,
		    "clock deadline expired early");
		check(host.deadline_active == 0u,
		    "clock deadline was not cleared");
		check(sim.ext_csd[SIM_HS_TIMING_OFF] == 1u &&
		    sim.ext_csd[SIM_BUS_WIDTH_OFF] == 1u,
		    "clock deadline changed a card byte");
		check((sim.sdhci[GTA4L_EMMC_REG_HOST_CONTROL] &
		    (SIM_HOST_CONTROL_4BIT | SIM_HOST_CONTROL_8BIT)) ==
		    SIM_HOST_CONTROL_4BIT,
		    "clock deadline changed the host width");
	} else if (scenario_is(scenario, "recover-deadline-reset")) {
		prepare_hs_width(&sim, &host, 4u, ext);
		sim.bus_test_dat_inhibit = 1;
		sim.bus_test_reset_stuck = 1;
		memset(&both, 0, sizeof(both));
		result = gta4l_emmc_recover_width_and_timing(&host, ext, &both,
		    20u);
		check(result == GTA4L_EMMC_ERR_DEADLINE,
		    "deadline expiry was not reported in the data reset");
		check(both.result == GTA4L_EMMC_ERR_DEADLINE &&
		    both.cmd6_attempts == 0u,
		    "data-reset deadline fields mismatch");
		check(both.elapsed_ticks >= 20000u,
		    "data-reset deadline expired early");
		check(host.deadline_active == 0u,
		    "data-reset deadline was not cleared");
		check(sim.ext_csd[SIM_HS_TIMING_OFF] == 1u &&
		    sim.ext_csd[SIM_BUS_WIDTH_OFF] == 1u,
		    "data-reset deadline changed a card byte");
		check((sim.sdhci[GTA4L_EMMC_REG_HOST_CONTROL] &
		    (SIM_HOST_CONTROL_4BIT | SIM_HOST_CONTROL_8BIT)) ==
		    SIM_HOST_CONTROL_4BIT,
		    "data-reset deadline changed the host width");
	} else if (scenario_is(scenario, "recover-deadline-cmd6")) {
		prepare_hs_width(&sim, &host, 4u, ext);
		sim.cmd6_no_cc = 1;
		memset(&both, 0, sizeof(both));
		result = gta4l_emmc_recover_width_and_timing(&host, ext, &both,
		    20u);
		check(result == GTA4L_EMMC_ERR_DEADLINE,
		    "deadline expiry was not reported in the CMD6 poll");
		check(both.result == GTA4L_EMMC_ERR_DEADLINE &&
		    both.hs_result == GTA4L_EMMC_ERR_DEADLINE &&
		    both.cmd6_attempts == 1u,
		    "CMD6 deadline fields mismatch");
		check(both.elapsed_ticks >= 20000u,
		    "CMD6 deadline expired early");
		check(host.deadline_active == 0u,
		    "CMD6 deadline was not cleared");
		check(sim.ext_csd[SIM_HS_TIMING_OFF] == 1u &&
		    sim.ext_csd[SIM_BUS_WIDTH_OFF] == 1u,
		    "CMD6 deadline changed a card byte");
		check((sim.sdhci[GTA4L_EMMC_REG_HOST_CONTROL] &
		    (SIM_HOST_CONTROL_4BIT | SIM_HOST_CONTROL_8BIT)) ==
		    SIM_HOST_CONTROL_4BIT,
		    "CMD6 deadline changed the host width");
	} else if (scenario_is(scenario, "deadline-api-expiry")) {
		gta4l_emmc_deadline_arm(&host, 10u);
		check(host.deadline_active == 1u,
		    "exported deadline arm did not arm");
		check(gta4l_emmc_deadline_check(&host) == GTA4L_EMMC_OK,
		    "exported deadline check expired before the budget");
		sim_delay_us(&sim, 10000u);
		check(gta4l_emmc_deadline_check(&host) ==
		    GTA4L_EMMC_ERR_DEADLINE,
		    "exported deadline check did not expire at equality");
		gta4l_emmc_deadline_clear(&host);
		check(host.deadline_active == 0u,
		    "exported deadline clear left the deadline armed");
		check(gta4l_emmc_deadline_check(&host) == GTA4L_EMMC_OK,
		    "exported deadline check failed after clear");
	} else if (scenario_is(scenario, "deadline-start-hs")) {
		uint64_t start;

		sim.cmd13_never_ready = 1;
		start = sim.time_us;
		gta4l_emmc_deadline_arm(&host, 5u);
		memset(&hs, 0, sizeof(hs));
		result = gta4l_emmc_set_hs_timing(&host, 1u, &hs);
		check(result == GTA4L_EMMC_ERR_DEADLINE,
		    "HS-entry deadline expiry was not reported");
		check(hs.switch_result == GTA4L_EMMC_ERR_DEADLINE,
		    "HS-entry deadline fields mismatch");
		check(sim.ext_csd[SIM_HS_TIMING_OFF] == 1u,
		    "HS-entry deadline did not observe the card switch");
		check(host.deadline_active == 1u,
		    "HS-entry helper cleared the caller budget");
		check(sim.time_us - start >= 5000u,
		    "HS-entry deadline expired early");
		gta4l_emmc_deadline_clear(&host);
		check(host.deadline_active == 0u,
		    "HS-entry deadline was not cleared");
	} else if (scenario_is(scenario, "deadline-start-width")) {
		uint64_t start;

		sim.cmd13_never_ready = 1;
		start = sim.time_us;
		gta4l_emmc_deadline_arm(&host, 5u);
		memset(&bus, 0, sizeof(bus));
		result = gta4l_emmc_set_bus_width_verified(&host, 8u, &bus);
		check(result == GTA4L_EMMC_ERR_WIDTH_RESTORE,
		    "switch deadline expiry was not terminal");
		check(bus.switch_result == GTA4L_EMMC_ERR_DEADLINE,
		    "switch deadline fields mismatch");
		check(bus.rollback_result == GTA4L_EMMC_ERR_WIDTH_RESTORE,
		    "switch deadline recorded a clean rollback");
		check(bus.verified == 0u,
		    "switch deadline recorded a verified width");
		check(bus.cmd6_attempts == 3u,
		    "switch deadline CMD6 count mismatch");
		check(host.deadline_active == 1u,
		    "switch helper cleared the caller budget");
		check((sim.sdhci[GTA4L_EMMC_REG_HOST_CONTROL] &
		    (SIM_HOST_CONTROL_4BIT | SIM_HOST_CONTROL_8BIT)) == 0u,
		    "switch deadline left a host width bit");
		check(sim.time_us - start >= 5000u,
		    "switch deadline expired early");
		gta4l_emmc_deadline_clear(&host);
		check(host.deadline_active == 0u,
		    "switch deadline was not cleared");
	} else if (scenario_is(scenario, "deadline-start-rollback")) {
		uint64_t start;

		sim.bus_width_verify_mismatch = 1;
		sim.bus_width_restore_no_cc = 1;
		start = sim.time_us;
		gta4l_emmc_deadline_arm(&host, 500u);
		memset(&bus, 0, sizeof(bus));
		result = gta4l_emmc_set_bus_width_verified(&host, 8u, &bus);
		check(result == GTA4L_EMMC_ERR_WIDTH_RESTORE,
		    "rollback deadline expiry was not terminal");
		check(bus.switch_result == GTA4L_EMMC_ERR_BUS_WIDTH,
		    "rollback deadline lost the switch failure");
		check(bus.rollback_result == GTA4L_EMMC_ERR_WIDTH_RESTORE,
		    "rollback deadline recorded a clean rollback");
		check(bus.verified == 0u,
		    "rollback deadline recorded a verified width");
		check(bus.cmd6_attempts == 3u,
		    "rollback deadline CMD6 count mismatch");
		check(host.deadline_active == 1u,
		    "rollback helper cleared the caller budget");
		check(sim.ext_csd[SIM_BUS_WIDTH_OFF] ==
		    GTA4L_EMMC_EXT_CSD_BUS_WIDTH_8,
		    "rollback deadline changed the attempted card width");
		check((sim.sdhci[GTA4L_EMMC_REG_HOST_CONTROL] &
		    (SIM_HOST_CONTROL_4BIT | SIM_HOST_CONTROL_8BIT)) == 0u,
		    "rollback deadline left a host width bit");
		check(sim.time_us - start >= 500000u,
		    "rollback deadline expired early");
		gta4l_emmc_deadline_clear(&host);
		check(host.deadline_active == 0u,
		    "rollback deadline was not cleared");
	} else if (scenario_is(scenario, "recover-both-arg")) {
		result = gta4l_emmc_recover_width_and_timing(&host, 0, &both,
		    9500u);
		check(result == GTA4L_EMMC_ERR_ARG,
		    "null baseline was accepted");
		{
			struct gta4l_emmc_host fresh;

			memset(&fresh, 0, sizeof(fresh));
			fresh.ops = &sim_ops;
			fresh.context = &sim;
			result = gta4l_emmc_recover_width_and_timing(&fresh,
			    ext, &both, 9500u);
			check(result == GTA4L_EMMC_ERR_ARG,
			    "recover ran without init");
			check(sim.cmd6_count == 0u,
			    "recover without init issued a CMD6");
		}
	} else if (scenario_is(scenario, "multi-stop-tc-only") ||
	    scenario_is(scenario, "multi-stop-late-cc") ||
	    scenario_is(scenario, "multi-stop-busy-timeout") ||
	    scenario_is(scenario, "multi-stop-crc") ||
	    scenario_is(scenario, "multi-stop-late-error")) {
		result = gta4l_emmc_read_multi(&host, 2u,
		    SIM_MB_TEST_BLOCKS, mb_blocks);
		if (scenario_is(scenario, "multi-stop-crc") ||
		    scenario_is(scenario, "multi-stop-late-error")) {
			check(result == GTA4L_EMMC_ERR_CMD_CRC,
			    "CMD12 CRC not reported");
			check((host.multi_stop_error &
			    GTA4L_EMMC_INT_ERR_CMD_CRC) != 0,
			    "CMD12 terminal capture lost the CRC error");
		} else {
			check(result == GTA4L_EMMC_ERR_CMD_TIMEOUT,
			    "CMD12 completion timeout not reported");
		}
		check(host.fail_valid == 1,
		    "CMD12 stop failure was not captured");
		check(host.fail_index == GTA4L_EMMC_CMD12,
		    "stop failure did not capture CMD12");
		check(host.fail_command == 0x0C1Bu,
		    "failed CMD12 encoding mismatch");
		check(host.multi_block == SIM_MB_TEST_BLOCKS - 1u,
		    "data completed but the ordinal was not the last block");
		check(host.multi_stop_valid == 1u,
		    "failed CMD12 was not marked attempted");
		check(host.multi_stop_capture_valid == 1u,
		    "failed CMD12 terminal state was not captured");
		check(sim.mb_stop_count == 1,
		    "failed stop was not attempted exactly once");
		if (scenario_is(scenario, "multi-stop-tc-only")) {
			check((host.multi_stop_normal &
			    GTA4L_EMMC_INT_CC) == 0,
			    "TC-only stop captured a command completion");
			check((host.multi_stop_normal &
			    GTA4L_EMMC_INT_TC) != 0,
			    "TC-only stop lost the transfer completion");
			check(host.multi_stop_result ==
			    GTA4L_EMMC_ERR_CMD_TIMEOUT,
			    "TC-only stop result mismatch");
		}
		if (scenario_is(scenario, "multi-stop-busy-timeout")) {
			check((host.multi_stop_normal &
			    GTA4L_EMMC_INT_CC) != 0,
			    "busy-timeout stop lost the command completion");
			check((host.multi_stop_normal &
			    GTA4L_EMMC_INT_TC) == 0,
			    "busy-timeout stop captured a transfer completion");
			check(host.multi_stop_result ==
			    GTA4L_EMMC_ERR_CMD_TIMEOUT,
			    "busy-timeout stop result mismatch");
		}
		if (scenario_is(scenario, "multi-stop-late-cc")) {
			check(host.multi_stop_result ==
			    GTA4L_EMMC_ERR_CMD_TIMEOUT,
			    "late-CC stop result mismatch");
		}
		if (scenario_is(scenario, "multi-stop-crc") ||
		    scenario_is(scenario, "multi-stop-late-error")) {
			check(host.multi_stop_result ==
			    GTA4L_EMMC_ERR_CMD_CRC,
			    "CRC stop result mismatch");
		}
	} else if (scenario_is(scenario, "read-ext-csd")) {
		result = gta4l_emmc_read_ext_csd(&host, ext);
		check(result == GTA4L_EMMC_OK, "EXT_CSD read failed");
		check(ext[GTA4L_EMMC_EXT_CSD_REV_OFF] == 8u,
		    "EXT_CSD revision mismatch");
	} else if (scenario_is(scenario, "read-pio-settle")) {
		uint64_t first;

		result = gta4l_emmc_read_ext_csd(&host, ext);
		check(result == GTA4L_EMMC_OK,
		    "first settled EXT_CSD read failed");
		first = sim.cmd_issue_time_us[GTA4L_EMMC_CMD8];
		result = gta4l_emmc_read_ext_csd(&host, ext);
		check(result == GTA4L_EMMC_OK,
		    "second settled EXT_CSD read failed");
		check(sim.cmd_issue_time_us[GTA4L_EMMC_CMD8] - first >=
		    GTA4L_EMMC_LOW_CLK_SETTLE_US,
		    "back-to-back PIO reads lost the low-clock settle");
	} else if (scenario_is(scenario, "cmd2-normalized") ||
	    scenario_is(scenario, "cmd3-identify") ||
	    scenario_is(scenario, "cmd3-stale-cc") ||
	    scenario_is(scenario, "cmd3-enable-readback")) {
		check(result == GTA4L_EMMC_OK, "initialization failed");
		if (result != GTA4L_EMMC_OK) {
			fprintf(stderr, "init result %d\n", result);
			return 1;
		}
		if (scenario_is(scenario, "cmd2-normalized")) {
			uint32_t start;

			check(host.cmd2_capture_valid == 1u,
			    "normalized-layout run did not capture CMD2");
			check(host.cmd2_raw_response[0] == 0x15010044u &&
			    host.cmd2_raw_response[1] == 0x5836384Du &&
			    host.cmd2_raw_response[2] == 0x42009005u &&
			    host.cmd2_raw_response[3] == 0xF4661978u,
			    "CMD2 raw capture lost the photographed layout");
			check(host.cid[0] == 0x66197842u &&
			    host.cid[1] == 0x00900558u &&
			    host.cid[2] == 0x36384D15u &&
			    host.cid[3] == 0x01004400u,
			    "decoded CID did not follow the standard SDHCI "
			    "normalization");
			check(host.cid[0] != host.cmd2_raw_response[0] ||
			    host.cid[1] != host.cmd2_raw_response[1] ||
			    host.cid[2] != host.cmd2_raw_response[2] ||
			    host.cid[3] != host.cmd2_raw_response[3],
			    "raw layout and decoded CID were not kept "
			    "distinct");
			start = response_window_find(&sim,
			    GTA4L_EMMC_CMD2, 0);
			check(start != 0xFFFFFFFFu,
			    "CMD2 window was not read as a group");
			if (start != 0xFFFFFFFFu) {
				check(sim.response_read_clear[start] ==
				    sim.cmd_issue_clear[GTA4L_EMMC_CMD2],
				    "CMD2 window was captured after the "
				    "post-command clear");
			}
		}
		if (scenario_is(scenario, "cmd3-identify")) {
			check(host.pre_cmd3_capture_valid == 1u,
			    "identify-status run did not capture pre-CMD3 "
			    "state");
			check((host.pre_cmd3_normal &
			    GTA4L_EMMC_INT_CC) == 0,
			    "pre-CMD3 status already held a completion");
			check(host.pre_cmd3_normal_enable ==
			    (GTA4L_EMMC_INT_CC | GTA4L_EMMC_INT_TC |
			    SIM_INT_BWR | GTA4L_EMMC_INT_BRR),
			    "pre-CMD3 normal enables do not match the core");
			check(host.pre_cmd3_error_enable ==
			    GTA4L_EMMC_INT_ERR_MASK,
			    "pre-CMD3 error enables do not match the core");
			check(host.poll_capture_valid == 1u,
			    "identify-status run did not record the CMD3 "
			    "poll");
			check(host.poll_index == GTA4L_EMMC_CMD3,
			    "identify-status poll is not for CMD3");
			check(host.timeout_capture_valid == 0u,
			    "identify-status run recorded a timeout capture");
			check(host.cmd3_timeline_count == 0u,
			    "capture-disabled run stored timeline entries");
			check(host.pre_cmd3_response_valid == 0u,
			    "capture-disabled run recorded a pre-CMD3 "
			    "response");
		}
		if (scenario_is(scenario, "cmd3-stale-cc")) {
			check(host.pre_cmd3_capture_valid == 1u,
			    "stale-CC run did not capture pre-CMD3 state");
			check((host.pre_cmd3_normal &
			    GTA4L_EMMC_INT_CC) != 0,
			    "stale completion did not survive the pre-CMD3 "
			    "clear");
			check(host.poll_capture_valid == 1u,
			    "stale-CC run did not record the CMD3 poll");
			check((host.poll_first_normal &
			    GTA4L_EMMC_INT_CC) != 0,
			    "stale-CC poll did not observe a completion");
		}
		if (scenario_is(scenario, "cmd3-enable-readback")) {
			check(host.pre_cmd3_capture_valid == 1u,
			    "enable-readback run did not capture pre-CMD3 "
			    "state");
			check(host.pre_cmd3_normal_enable == 0u,
			    "normal enable readback mismatch was not "
			    "captured");
			check(host.pre_cmd3_error_enable == 0u,
			    "error enable readback mismatch was not "
			    "captured");
			check(host.poll_capture_valid == 1u,
			    "enable-readback run did not record the CMD3 "
			    "poll");
		}
	} else if (scenario_is(scenario, "cmd3-retry-clean") ||
	    scenario_is(scenario, "cmd3-retry-pass")) {
		uint32_t expected_attempts =
		    scenario_is(scenario, "cmd3-retry-pass") ? 2u : 1u;

		check(result == GTA4L_EMMC_OK,
		    "CMD3 retry scenario init failed");
		check(host.cmd3_retry_enabled == 1u,
		    "CMD3 retry was not enabled by the scenario");
		check(host.cmd3_attempt_count == expected_attempts,
		    "CMD3 attempt count mismatch");
		check(host.cmd3_retry_engaged ==
		    ((expected_attempts == 2u) ? 1u : 0u),
		    "CMD3 retry engagement flag mismatch");
		check(host.cmd3_retry_ok ==
		    ((expected_attempts == 2u) ? 1u : 0u),
		    "CMD3 retry success flag mismatch");
		check(sim.cmd3_count == expected_attempts,
		    "the core did not issue exactly the expected CMD3 count");
		check(sim.cmd3_arguments[0] ==
		    (GTA4L_EMMC_DEFAULT_RCA << 16),
		    "the first CMD3 argument changed");
		if (expected_attempts == 2u) {
			check(sim.cmd3_arguments[1] ==
			    (GTA4L_EMMC_DEFAULT_RCA << 16),
			    "the duplicate CMD3 did not use the same argument");
			check(host.cmd3_attempt[0].number == 1u,
			    "the first CMD3 record is missing");
			check(host.cmd3_attempt[0].result ==
			    GTA4L_EMMC_ERR_CMD_TIMEOUT,
			    "the first CMD3 timeout was not recorded");
			check(host.cmd3_attempt[0].fail_valid == 1u &&
			    host.cmd3_attempt[0].timeout_valid == 1u &&
			    host.cmd3_attempt[0].poll_valid == 1u,
			    "the first CMD3 timeout capture is incomplete");
			check(host.cmd3_attempt[1].number == 2u,
			    "the second CMD3 record is missing");
			check(host.cmd3_attempt[1].result == GTA4L_EMMC_OK,
			    "the duplicate CMD3 result was not clean");
			check(host.cmd3_attempt[1].r1_error == 0u,
			    "the duplicate CMD3 recorded an R1 error");
			check(host.cmd3_attempt[1].poll_valid == 1u,
			    "the duplicate CMD3 poll was not recorded");
			check(host.cmd3_attempt[1].response[0] ==
			    0x00000900u,
			    "the duplicate CMD3 R1 response was lost");
		} else {
			check(host.cmd3_attempt[0].number == 1u,
			    "the clean CMD3 record is missing");
			check(host.cmd3_attempt[0].result == GTA4L_EMMC_OK,
			    "the clean CMD3 result was not recorded");
			check(host.cmd3_attempt[0].fail_valid == 0u,
			    "a clean CMD3 recorded a failure");
		}
	} else if (scenario_is(scenario, "cmd7-cc-then-tc") ||
	    scenario_is(scenario, "cmd7-tc-then-cc") ||
	    scenario_is(scenario, "cmd7-simultaneous") ||
	    scenario_is(scenario, "cmd7-terminal-change") ||
	    scenario_is(scenario, "cmd7-last-poll") ||
	    scenario_is(scenario, "cmd7-delayed-release") ||
	    scenario_is(scenario, "cmd7-dat0-late-release") ||
	    scenario_is(scenario, "cmd7-stale-status") ||
	    scenario_is(scenario, "cmd0-irrelevant-tc") ||
	    scenario_is(scenario, "cmd2-irrelevant-tc") ||
	    scenario_is(scenario, "cmd3-irrelevant-tc")) {
		check(host.cmd7_pre_capture_valid == 1u,
		    "CMD7 success did not capture the pre-command state");
		check(host.cmd7_poll_capture_valid == 1u,
		    "CMD7 success did not record the poll");
		check(host.cmd7_term_capture_valid == 1u,
		    "CMD7 success did not capture the terminal state");
		check(host.cmd7_cc_valid == 1u,
		    "CMD7 success did not observe CC");
		check(host.cmd7_tc_valid == 1u,
		    "CMD7 success did not observe TC");
		check((host.cmd7_poll_or_normal & GTA4L_EMMC_INT_CC) != 0,
		    "CMD7 poll mask lost the observed CC");
		check((host.cmd7_poll_or_normal & GTA4L_EMMC_INT_TC) != 0,
		    "CMD7 poll mask lost the observed TC");
		if (scenario_is(scenario, "cmd7-terminal-change")) {
			check(host.cmd7_poll_last_normal ==
			    (GTA4L_EMMC_INT_CC | GTA4L_EMMC_INT_TC),
			    "terminal-change poll last sample is not CC|TC");
			check(host.cmd7_term_normal ==
			    (GTA4L_EMMC_INT_CC | GTA4L_EMMC_INT_TC |
			    GTA4L_EMMC_INT_BRR),
			    "CMD7 terminal sample lost the post-poll status "
			    "change");
		} else {
			check(host.cmd7_term_normal ==
			    (GTA4L_EMMC_INT_CC | GTA4L_EMMC_INT_TC),
			    "CMD7 terminal sample does not hold both "
			    "completions");
		}
		check(host.last_step == GTA4L_EMMC_STEP_READY,
		    "CMD7 success did not reach READY");
		check(sim.cmd_count == 8u,
		    "CMD7 success did not complete identification");
		check(sim.cmd7_early_command == 0,
		    "a command was submitted before the busy release");
		check(sim.response_read_before_cc == 0,
		    "the response window was read before CC");
		if (scenario_is(scenario, "cmd7-cc-then-tc")) {
			check(host.cmd7_cc_iteration == 0u,
			    "CC-then-TC run did not observe CC first");
			check(host.cmd7_tc_iteration == 5u,
			    "CC-then-TC run did not observe TC after five poll "
			    "intervals");
			check(host.cmd7_poll_iterations == 6u,
			    "CC-then-TC run polled for the wrong number of "
			    "iterations");
			check(host.cmd7_poll_ticks == 50u,
			    "CC-then-TC poll ticks do not match the modeled "
			    "busy interval");
			check(host.cmd7_trace_count == 2u,
			    "CC-then-TC trace does not hold both samples");
			check(host.cmd7_trace[0].normal ==
			    GTA4L_EMMC_INT_CC &&
			    host.cmd7_trace[1].normal ==
			    (GTA4L_EMMC_INT_CC | GTA4L_EMMC_INT_TC),
			    "CC-then-TC trace samples changed");
		}
		if (scenario_is(scenario, "cmd7-tc-then-cc")) {
			check(host.cmd7_tc_valid == 1u &&
			    host.cmd7_tc_iteration == 0u,
			    "TC-then-CC run did not observe TC first");
			check(host.cmd7_cc_iteration == 1u,
			    "TC-then-CC run did not observe CC on the second "
			    "sample");
			check(host.cmd7_trace_count == 2u,
			    "TC-then-CC trace does not hold both samples");
			check(host.cmd7_trace[0].normal ==
			    GTA4L_EMMC_INT_TC,
			    "TC-then-CC trace first sample is not TC");
			check(host.cmd7_trace[1].normal ==
			    (GTA4L_EMMC_INT_TC | GTA4L_EMMC_INT_CC),
			    "TC-then-CC trace second sample is not TC|CC");
		}
		if (scenario_is(scenario, "cmd7-simultaneous")) {
			check(host.cmd7_cc_iteration == 0u &&
			    host.cmd7_tc_iteration == 0u,
			    "simultaneous completion was not seen on the first "
			    "sample");
			check(host.cmd7_poll_iterations == 1u,
			    "zero-length busy interval polled more than once");
			check(host.cmd7_trace_count == 1u,
			    "simultaneous completion produced a transition "
			    "trace");
		}
		if (scenario_is(scenario, "cmd7-last-poll")) {
			check(host.cmd7_cc_iteration ==
			    (GTA4L_EMMC_CMD_TIMEOUT_US /
			    GTA4L_EMMC_POLL_STEP_US) - 1u &&
			    host.cmd7_tc_iteration ==
			    (GTA4L_EMMC_CMD_TIMEOUT_US /
			    GTA4L_EMMC_POLL_STEP_US) - 1u,
			    "last-poll completion was not seen on the final "
			    "permitted sample");
			check(host.cmd7_poll_iterations ==
			    GTA4L_EMMC_CMD_TIMEOUT_US /
			    GTA4L_EMMC_POLL_STEP_US,
			    "last-poll run did not consume the full budget");
			check(host.cmd7_poll_ticks ==
			    (uint64_t)(host.cmd7_poll_iterations - 1u) *
			    GTA4L_EMMC_POLL_STEP_US,
			    "last-poll tick count does not match the modeled "
			    "delays");
		}
		if (scenario_is(scenario, "cmd7-delayed-release")) {
			check(host.cmd7_tc_iteration == 20u,
			    "delayed release was not observed at 200 us");
			check(host.cmd7_poll_ticks == 200u,
			    "delayed-release poll ticks are not 200 us");
			check(sim.cmd7_release_time_us ==
			    sim.cmd7_issue_time_us + 200u,
			    "busy release time is not issue + 200 us");
			check(sim.cmd7_next_issue_time_us >=
			    sim.cmd7_release_time_us,
			    "the next command was issued before the busy "
			    "release");
			check(sim.cmd7_next_index == GTA4L_EMMC_CMD13,
			    "the command after CMD7 is not CMD13");
		}
		if (scenario_is(scenario, "cmd7-dat0-late-release")) {
			check(sim.cmd7_next_index == GTA4L_EMMC_CMD13,
			    "the command after the late DAT0 release is not "
			    "CMD13");
			check(sim.cmd7_next_issue_time_us >=
			    sim.cmd7_issue_time_us +
			    GTA4L_EMMC_CMD_TIMEOUT_US,
			    "init issued CMD13 before the busy helper bound");
			check(sim.cmd7_next_issue_time_us <
			    sim.cmd7_issue_time_us +
			    GTA4L_EMMC_CMD_TIMEOUT_US +
			    (uint64_t)4u * GTA4L_EMMC_POLL_STEP_US,
			    "init did not fall through promptly after the "
			    "busy helper bound");
		}
		if (scenario_is(scenario, "cmd7-stale-status")) {
			check(host.cmd7_pre_normal == 0u,
			    "stale completion survived the pre-CMD7 clear");
			check(host.cmd7_pre_error == 0u,
			    "stale error survived the pre-CMD7 clear");
		}
		if (scenario_is(scenario, "cmd3-irrelevant-tc")) {
			check(host.poll_capture_valid == 1u,
			    "irrelevant-TC CMD3 poll was not recorded");
			check(host.poll_iterations == 1u,
			    "irrelevant TC did not stop the CMD3 poll at CC");
			check((host.poll_first_normal &
			    GTA4L_EMMC_INT_CC) != 0 &&
			    (host.poll_first_normal &
			    GTA4L_EMMC_INT_TC) != 0,
			    "irrelevant-TC CMD3 poll did not observe CC|TC");
		}
		if (scenario_is(scenario, "cmd0-irrelevant-tc") ||
		    scenario_is(scenario, "cmd2-irrelevant-tc") ||
		    scenario_is(scenario, "cmd3-irrelevant-tc")) {
			check(host.timeout_capture_valid == 0u,
			    "an irrelevant TC caused a command timeout");
		}
	} else if (scenario_is(scenario, "cmd3-timeline-clean")) {
		check(result == GTA4L_EMMC_OK,
		    "the timeline-clean init failed");
		check(host.cmd3_timeline_enabled == 1u,
		    "the timeline-clean scenario did not enable capture");
		check(host.cmd3_timeline_count == 1u,
		    "the timeline-clean run did not store one scheduled "
		    "sample");
		check(host.cmd3_timeline_overflow == 0u,
		    "the timeline-clean run overflowed");
		check(host.cmd3_timeline[0].kind ==
		    GTA4L_EMMC_CMD3_TRACE_SCHEDULED,
		    "the first timeline slot is not a scheduled sample");
		check(host.cmd3_timeline[0].iteration == 0u &&
		    host.cmd3_timeline[0].response0 == 0x00000900u &&
		    host.cmd3_timeline[0].valid == 1u,
		    "the scheduled timeline sample changed");
		check(host.cmd3_timeline[
		    GTA4L_EMMC_CMD3_TIMELINE_ENTRIES - 1u].kind ==
		    GTA4L_EMMC_CMD3_TRACE_TERM_SUCCESS,
		    "the reserved terminal slot does not hold the "
		    "completion");
		check(host.cmd3_attempt_count == 1u,
		    "the timeline-clean run did not record one CMD3 attempt");
		check(sim.cmd3_count == 1u,
		    "the timeline-clean run issued more than one CMD3");
	} else if (scenario_is(scenario, "cmd3-timeline-stale-cc")) {
		check(result == GTA4L_EMMC_OK,
		    "the timeline stale-CC init failed");
		check(host.cmd3_timeline_count == 1u,
		    "the timeline stale-CC run stored the wrong sample "
		    "count");
		check(host.pre_cmd3_response_valid == 1u,
		    "the timeline stale-CC run did not read the pre-CMD3 "
		    "response");
		check((host.pre_cmd3_normal & GTA4L_EMMC_INT_CC) != 0,
		    "the timeline stale-CC run lost the post-clear "
		    "completion");
		check(host.cmd3_timeline[0].kind ==
		    GTA4L_EMMC_CMD3_TRACE_SCHEDULED,
		    "the timeline stale-CC run lost the scheduled sample");
		check(sim.cmd3_count == 1u,
		    "the timeline stale-CC run replayed CMD3");
	} else if (scenario_is(scenario, "cmd3-timeline-timeout") ||
	    scenario_is(scenario, "cmd3-timeline-short-budget") ||
	    scenario_is(scenario, "cmd3-timeline-saturation")) {
		check(result == GTA4L_EMMC_ERR_CMD_TIMEOUT,
		    "the timeline boundary run did not time out");
		check(host.cmd3_timeline_enabled == 1u,
		    "the timeline boundary scenario did not enable capture");
		check(host.cmd3_timeline_count == SIM_TIMELINE_EXPECT_COUNT,
		    "the timeline boundary run stored the wrong number of "
		    "scheduled samples");
		check(host.cmd3_timeline_overflow ==
		    SIM_TIMELINE_EXPECT_OVERFLOW,
		    "the bounded timeline overflowed by the wrong amount");
		check(host.cmd3_timeline[
		    SIM_TIMELINE_EXPECT_COUNT - 1u].kind ==
		    GTA4L_EMMC_CMD3_TRACE_SCHEDULED,
		    "the last expected timeline slot is not scheduled");
		check(host.cmd3_timeline[
		    SIM_TIMELINE_EXPECT_COUNT - 1u].iteration ==
		    SIM_TIMELINE_EXPECT_LAST,
		    "the last expected timeline sample has the wrong "
		    "iteration");
		check(host.cmd3_timeline[
		    GTA4L_EMMC_CMD3_TIMELINE_ENTRIES - 1u].kind ==
		    GTA4L_EMMC_CMD3_TRACE_TERM_TIMEOUT,
		    "the reserved terminal slot does not hold the timeout");
		check(host.cmd3_timeline[
		    GTA4L_EMMC_CMD3_TIMELINE_ENTRIES - 1u].iteration ==
		    SIM_TIMELINE_EXPECT_TERMINAL,
		    "the terminal timeout has the wrong iteration");
		if (SIM_TIMELINE_EXPECT_COUNT <
		    GTA4L_EMMC_CMD3_TIMELINE_SCHEDULES) {
			check(host.cmd3_timeline[
			    SIM_TIMELINE_EXPECT_COUNT].kind ==
			    GTA4L_EMMC_CMD3_TRACE_NONE,
			    "the bounded timeline stored beyond its expected "
			    "count");
			check(host.cmd3_timeline[
			    SIM_TIMELINE_EXPECT_COUNT].valid == 0u,
			    "the bounded timeline invented a valid entry "
			    "beyond its expected count");
		}
		check(host.cmd3_attempt_count == 1u,
		    "the timeline boundary run did not record one CMD3 "
		    "attempt");
		check(sim.cmd3_count == 1u,
		    "the no-retry timeline run replayed CMD3");
	} else if (scenario_is(scenario, "cmd3-timeline-mixed")) {
		check(result == GTA4L_EMMC_ERR_ARG,
		    "mixed capture/retry configuration was not refused");
		check(sim.cmd_count == 0u,
		    "the refused mixed configuration issued a command");
		check(host.cmd3_timeline_enabled == 1u &&
		    host.cmd3_retry_enabled == 1u,
		    "the mixed configuration flags changed before refusal");
	} else if (scenario_is(scenario, "cmd3-timeline-reinit")) {
		check(result == GTA4L_EMMC_OK,
		    "the timeline-reinit first run failed");
		check(host.cmd3_timeline_count == 1u &&
		    host.cmd3_timeline[
		    GTA4L_EMMC_CMD3_TIMELINE_ENTRIES - 1u].valid == 1u,
		    "the timeline-reinit first run stored no trace");
		sim.card_never_ready = 1;
		result = gta4l_emmc_init(&host);
		check(result == GTA4L_EMMC_ERR_CARD_NOT_READY,
		    "the timeline-reinit second run did not fail as "
		    "scripted");
		check(host.cmd3_timeline_enabled == 1u,
		    "reinitialization discarded the caller enable");
		check(host.cmd3_timeline_count == 0u &&
		    host.cmd3_timeline_overflow == 0u,
		    "reinitialization left the stale timeline counter");
		check(host.cmd3_timeline[0].valid == 0u &&
		    host.cmd3_timeline[
		    GTA4L_EMMC_CMD3_TIMELINE_ENTRIES - 1u].valid == 0u,
		    "reinitialization left stale timeline entries");
		check(host.cmd3_attempt_count == 0u,
		    "reinitialization left a stale CMD3 attempt");
	} else {
		switch (result) {
		case GTA4L_EMMC_ERR_VERSION:
			expected = scenario_is(scenario, "version");
			break;
		case GTA4L_EMMC_ERR_RESET:
			expected = scenario_is(scenario, "reset-timeout");
			break;
		case GTA4L_EMMC_ERR_CLOCK:
			expected = scenario_is(scenario, "clock-timeout") ||
			    scenario_is(scenario, "rcg-busy") ||
			    scenario_is(scenario, "clock-branch-apps-fail") ||
			    scenario_is(scenario, "clock-branch-ahb-fail");
			break;
		case GTA4L_EMMC_ERR_POWER:
			expected = scenario_is(scenario, "power-off") ||
			    scenario_is(scenario, "power-no-request") ||
			    scenario_is(scenario, "power-stuck") ||
			    scenario_is(scenario, "power-io-only") ||
			    scenario_is(scenario, "power-churn");
			break;
		case GTA4L_EMMC_ERR_CMD_TIMEOUT:
			expected = scenario_is(scenario, "cmd-timeout") ||
			    scenario_is(scenario, "cmd3-no-cc") ||
			    scenario_is(scenario, "cmd3-late-cc") ||
			    scenario_is(scenario, "cmd3-retry-fail") ||
			    scenario_is(scenario, "cmd7-tc-only") ||
			    scenario_is(scenario, "cmd7-fresh-window") ||
			    scenario_is(scenario, "cmd7-busy-error") ||
			    scenario_is(scenario, "cmd7-late-error") ||
			    scenario_is(scenario, "cmd7-terminal-error") ||
			    scenario_is(scenario, "cmd7-cc-only") ||
			    scenario_is(scenario, "cmd7-neither") ||
			    scenario_is(scenario, "cmd7-late-tc") ||
			    scenario_is(scenario, "cmd7-trace-overflow") ||
			    scenario_is(scenario, "cmd7-trace-plateau") ||
			    scenario_is(scenario, "cmd7-trace-return");
			break;
		case GTA4L_EMMC_ERR_CMD_CRC:
			expected = scenario_is(scenario, "cmd-crc") ||
			    scenario_is(scenario, "cmd-crc-with-cc") ||
			    scenario_is(scenario, "cmd-crc-snapshot") ||
			    scenario_is(scenario, "cmd0-crc") ||
			    scenario_is(scenario, "cmd1-crc") ||
			    scenario_is(scenario, "cmd2-crc-distinct") ||
			    scenario_is(scenario, "cmd2-crc-unchanged") ||
			    scenario_is(scenario, "cmd2-crc-ocr-like") ||
			    scenario_is(scenario, "cmd1-not-ready-then-ready-crc") ||
			    scenario_is(scenario,
			    "cmd1-timeout-recovery-crc") ||
			    scenario_is(scenario, "cmd1-crc-retire-short") ||
			    scenario_is(scenario, "cmd3-retry-later-fail") ||
			    scenario_is(scenario, "cmd9-late-error");
			break;
		case GTA4L_EMMC_ERR_CMD_INDEX:
			expected = scenario_is(scenario, "cmd-index");
			break;
		case GTA4L_EMMC_ERR_DATA_TIMEOUT:
			expected = scenario_is(scenario, "data-timeout-init") ||
			    scenario_is(scenario, "no-tc-init") ||
			    scenario_is(scenario, "no-brr-init") ||
			    scenario_is(scenario, "cmd7-data-timeout-after-cc");
			break;
		case GTA4L_EMMC_ERR_DATA_CRC:
			expected = scenario_is(scenario, "data-crc-init") ||
			    scenario_is(scenario, "cmd7-data-crc-after-cc");
			break;
		case GTA4L_EMMC_ERR_CARD_NOT_READY:
			expected = scenario_is(scenario, "card-not-ready") ||
			    scenario_is(scenario, "cmd1-timeout-exhausted");
			break;
		case GTA4L_EMMC_ERR_CARD_STATUS:
			expected = scenario_is(scenario, "cmd3-error") ||
			    scenario_is(scenario, "cmd3-retry-status");
			break;
		case GTA4L_EMMC_ERR_UNSUPPORTED:
			expected = scenario_is(scenario, "small-card") ||
			    scenario_is(scenario, "partition-access") ||
			    scenario_is(scenario, "data-sector-4k") ||
			    scenario_is(scenario, "data-sector-reserved");
			break;
		case GTA4L_EMMC_ERR_RESPONSE:
			expected = scenario_is(scenario, "bad-cid") ||
			    scenario_is(scenario, "bad-csd");
			break;
		default:
			expected = 0;
			break;
		}
		if (!expected) {
			fprintf(stderr, "FAIL: %s returned %d\n", scenario, result);
			failures++;
		}
		if (scenario_is(scenario, "cmd-crc") ||
		    scenario_is(scenario, "cmd-crc-with-cc") ||
		    scenario_is(scenario, "cmd-crc-snapshot") ||
		    scenario_is(scenario, "cmd0-crc") ||
		    scenario_is(scenario, "cmd1-crc") ||
		    scenario_is(scenario, "cmd2-crc-distinct") ||
		    scenario_is(scenario, "cmd2-crc-unchanged") ||
		    scenario_is(scenario, "cmd2-crc-ocr-like") ||
		    scenario_is(scenario, "cmd1-not-ready-then-ready-crc") ||
		    scenario_is(scenario, "cmd1-timeout-recovery-crc") ||
		    scenario_is(scenario, "cmd1-crc-retire-short") ||
		    scenario_is(scenario, "cmd9-late-error")) {
			check(host.fail_valid == 1,
			    "CRC failure was not captured");
			check((host.fail_error &
			    GTA4L_EMMC_INT_ERR_CMD_CRC) != 0,
			    "captured error is not CMD_CRC");
		}
		if (scenario_is(scenario, "cmd-crc") ||
		    scenario_is(scenario, "cmd-crc-with-cc") ||
		    scenario_is(scenario, "cmd-crc-snapshot") ||
		    scenario_is(scenario, "cmd2-crc-distinct") ||
		    scenario_is(scenario, "cmd2-crc-unchanged") ||
		    scenario_is(scenario, "cmd2-crc-ocr-like") ||
		    scenario_is(scenario, "cmd1-not-ready-then-ready-crc") ||
		    scenario_is(scenario, "cmd1-timeout-recovery-crc")) {
			check(sim.last_cmd == GTA4L_EMMC_CMD2,
			    "a later command was sent after the CMD2 CRC failure");
		}
		if (scenario_is(scenario, "cmd9-late-error")) {
			check(host.fail_index == GTA4L_EMMC_CMD9,
			    "late CMD9 error did not capture CMD9");
		}
		if (scenario_is(scenario, "cmd3-retry-fail")) {
			check(host.cmd3_attempt_count == 2u,
			    "both CMD3 attempts were not recorded");
			check(host.cmd3_retry_engaged == 1u &&
			    host.cmd3_retry_ok == 0u,
			    "the failed duplicate CMD3 flags are wrong");
			check(sim.cmd3_count == 2u,
			    "the core did not stop after the duplicate CMD3");
			check(host.cmd3_attempt[0].result ==
			    GTA4L_EMMC_ERR_CMD_TIMEOUT &&
			    host.cmd3_attempt[1].result ==
			    GTA4L_EMMC_ERR_CMD_TIMEOUT,
			    "the two CMD3 timeout records differ");
			check(host.cmd3_attempt[0].fail_valid == 1u &&
			    host.cmd3_attempt[1].fail_valid == 1u,
			    "a CMD3 timeout lost its fail record");
			check(host.fail_index == GTA4L_EMMC_CMD3,
			    "the terminal record is not CMD3");
			check(sim.last_cmd == GTA4L_EMMC_CMD3,
			    "a later command followed the failed retry");
		}
		if (scenario_is(scenario, "cmd3-retry-status")) {
			check(host.cmd3_attempt_count == 2u,
			    "the status-error retry was not recorded");
			check(host.cmd3_attempt[0].result ==
			    GTA4L_EMMC_ERR_CMD_TIMEOUT,
			    "the first CMD3 did not time out");
			check(host.cmd3_attempt[1].result ==
			    GTA4L_EMMC_ERR_CARD_STATUS &&
			    host.cmd3_attempt[1].r1_error == 1u,
			    "the duplicate CMD3 R1 error was not recorded");
			check((host.cmd3_attempt[1].response[0] &
			    GTA4L_EMMC_R1_ERROR_MASK) != 0u,
			    "the duplicate CMD3 R1 error bits were lost");
			check(host.fail_valid == 0u,
			    "an R1 status error was recorded as a transport "
			    "failure");
		}
		if (scenario_is(scenario, "cmd3-retry-later-fail")) {
			check(host.cmd3_attempt_count == 2u &&
			    host.cmd3_retry_engaged == 1u &&
			    host.cmd3_retry_ok == 1u,
			    "the retry did not cleanly complete before the "
			    "later failure");
			check(host.cmd3_attempt[1].result == GTA4L_EMMC_OK,
			    "the duplicate CMD3 result was not clean");
			check(sim.cmd3_count == 2u,
			    "the later failure issued another CMD3");
			check(host.fail_index == GTA4L_EMMC_CMD9,
			    "the later failure is not the CMD9 error");
		}
		if (scenario_is(scenario, "cmd1-crc-retire-short")) {
			check(sim.cmd1_crc_retire_us ==
			    (int)(GTA4L_EMMC_CMD1_CRC_RETIRE_US + 1u),
			    "short CRC-retire model is not one microsecond "
			    "longer than the candidate");
			check(sim.cmd1_crc_retire_pending == 1,
			    "short CRC-retire model was not armed");
			check(host.fail_index == GTA4L_EMMC_CMD2,
			    "short CRC-retire failure did not capture CMD2");
			check(host.fail_step == GTA4L_EMMC_STEP_CMD1,
			    "short CRC-retire failure step is not CMD1");
			check(sim.last_cmd == GTA4L_EMMC_CMD2,
			    "a later command followed the short CRC-retire "
			    "failure");
			check(sim.cmd_count == 3u,
			    "short CRC-retire run issued extra commands");
			check(sim.cmd2_time_us - sim.cmd1_ready_time_us ==
			    GTA4L_EMMC_CMD1_CRC_RETIRE_US,
			    "short CRC-retire CMD2 delay is not the candidate "
			    "8 us");
			check(host.cid[0] == 0u && host.cid[1] == 0u &&
			    host.cid[2] == 0u && host.cid[3] == 0u,
			    "short CRC-retire failure promoted a CID");
		}
		if (scenario_is(scenario, "cmd-crc-with-cc")) {
			check(host.fail_index == GTA4L_EMMC_CMD2,
			    "CC+CRC failure did not capture CMD2");
			check(host.fail_command == 0x0209u,
			    "CC+CRC CMD2 encoding mismatch");
			check((host.fail_normal & GTA4L_EMMC_INT_CC) != 0,
			    "CC bit was not captured with the CRC error");
			check(host.cid[0] == 0u && host.cid[1] == 0u &&
			    host.cid[2] == 0u && host.cid[3] == 0u,
			    "CRC-failed CID was promoted to the host CID");
		}
		if (scenario_is(scenario, "cmd-crc-snapshot")) {
			uint32_t expected[4];

			/* Mirror sim_set_response(): raw RESPONSE0..3 carry
			 * the normalized CID shifted left by the stripped CRC
			 * byte, so compare the snapshot in that layout. */
			expected[3] = sim.cid[0] >> 8;
			expected[2] = (sim.cid[1] >> 8) |
			    ((sim.cid[0] & 0xFFu) << 24);
			expected[1] = (sim.cid[2] >> 8) |
			    ((sim.cid[1] & 0xFFu) << 24);
			expected[0] = (sim.cid[3] >> 8) |
			    ((sim.cid[2] & 0xFFu) << 24);
			check(host.fail_index == GTA4L_EMMC_CMD2,
			    "snapshot failure did not capture CMD2");
			check(host.fail_response[0] == expected[0] &&
			    host.fail_response[1] == expected[1] &&
			    host.fail_response[2] == expected[2] &&
			    host.fail_response[3] == expected[3],
			    "raw CMD2 response was not snapshotted before clear");
			check(sim_read32(&sim, GTA4L_EMMC_SPACE_SDHCI,
			    GTA4L_EMMC_REG_RESPONSE) == 0u,
			    "simulator did not invalidate the response");
			check(host.cid[0] == 0u && host.cid[1] == 0u &&
			    host.cid[2] == 0u && host.cid[3] == 0u,
			    "snapshotted CRC-failed CID became the host CID");
		}
		if (scenario_is(scenario, "cmd1-timeout-recovery-crc")) {
			check(host.fail_index == GTA4L_EMMC_CMD2,
			    "recovered CMD1 timeout masked the CMD2 failure");
			check(host.fail_command == 0x0209u,
			    "CMD2 encoded command mismatch after CMD1 retry");
			check(host.fail_step == GTA4L_EMMC_STEP_CMD1,
			    "terminal failure step is not CMD1");
			check(host.cmd1_attempts == 2u,
			    "CMD2 failure run did not report two CMD1 attempts");
			check(host.cmd1_timeouts == 1u,
			    "CMD2 failure run did not report one CMD1 timeout");
			check(host.ocr ==
			    (GTA4L_EMMC_OCR_VALUE | 0x80000000u),
			    "CMD2 failure run did not cache the ready OCR");
			check(host.cmd1_response_valid == 1u,
			    "recovered CMD1 run did not mark its window valid");
			check(host.pre_cmd2_response_valid == 1u,
			    "recovered CMD1 run did not capture the pre-CMD2 "
			    "window");
			check(host.cmd1_response[0] ==
			    (GTA4L_EMMC_OCR_VALUE | 0x80000000u),
			    "recovered CMD1 run did not capture the ready OCR");
			check(host.fail_response[0] !=
			    host.pre_cmd2_response[0] ||
			    host.fail_response[1] !=
			    host.pre_cmd2_response[1] ||
			    host.fail_response[2] !=
			    host.pre_cmd2_response[2] ||
			    host.fail_response[3] !=
			    host.pre_cmd2_response[3],
			    "failed CMD2 window equals the pre-CMD2 window");
		}
		if (scenario_is(scenario, "cmd2-crc-distinct")) {
			uint32_t expected[4];
			uint32_t cmd1_start;
			uint32_t pre_start;
			uint32_t fail_start;

			expected[3] = sim.cid[0] >> 8;
			expected[2] = (sim.cid[1] >> 8) |
			    ((sim.cid[0] & 0xFFu) << 24);
			expected[1] = (sim.cid[2] >> 8) |
			    ((sim.cid[1] & 0xFFu) << 24);
			expected[0] = (sim.cid[3] >> 8) |
			    ((sim.cid[2] & 0xFFu) << 24);

			check(host.cmd1_response_valid == 1u,
			    "final CMD1 raw window was not marked valid");
			check(host.pre_cmd2_response_valid == 1u,
			    "pre-CMD2 raw window was not marked valid");
			check(host.cmd1_response[0] ==
			    (GTA4L_EMMC_OCR_VALUE | 0x80000000u),
			    "final CMD1 raw word 0 is not the ready OCR");
			check(host.cmd1_response[1] == 0x01020304u,
			    "final CMD1 raw word 1 was not captured");
			check(host.cmd1_response[2] == 0x05060708u,
			    "final CMD1 raw word 2 was not captured");
			check(host.cmd1_response[3] == 0x090A0B0Cu,
			    "final CMD1 raw word 3 was not captured");
			check(host.pre_cmd2_response[0] ==
			    host.cmd1_response[0] &&
			    host.pre_cmd2_response[1] ==
			    host.cmd1_response[1] &&
			    host.pre_cmd2_response[2] ==
			    host.cmd1_response[2] &&
			    host.pre_cmd2_response[3] ==
			    host.cmd1_response[3],
			    "pre-CMD2 window is not the post-CMD1 window");
			check(host.fail_response[0] == expected[0] &&
			    host.fail_response[1] == expected[1] &&
			    host.fail_response[2] == expected[2] &&
			    host.fail_response[3] == expected[3],
			    "failed-CMD2 window does not hold the raw CID "
			    "layout");
			check(host.fail_response[0] !=
			    host.pre_cmd2_response[0] &&
			    host.fail_response[1] !=
			    host.pre_cmd2_response[1] &&
			    host.fail_response[2] !=
			    host.pre_cmd2_response[2] &&
			    host.fail_response[3] !=
			    host.pre_cmd2_response[3],
			    "distinct CMD1/CMD2 windows share a word");

			cmd1_start = response_window_find(&sim,
			    GTA4L_EMMC_CMD1, 0);
			pre_start = response_window_find(&sim,
			    GTA4L_EMMC_CMD1, 1);
			fail_start = response_window_find(&sim,
			    GTA4L_EMMC_CMD2, 0);
			check(cmd1_start != 0xFFFFFFFFu,
			    "post-CMD1 window was not read as a group");
			check(pre_start != 0xFFFFFFFFu,
			    "pre-CMD2 window was not read as a group");
			check(fail_start != 0xFFFFFFFFu,
			    "failed-CMD2 window was not read as a group");
			if ((cmd1_start != 0xFFFFFFFFu) &&
			    (pre_start != 0xFFFFFFFFu) &&
			    (fail_start != 0xFFFFFFFFu)) {
				check(sim.response_read_clear[pre_start] >
				    sim.response_read_clear[cmd1_start],
				    "pre-CMD2 window was not captured after a "
				    "later status clear");
				check(sim.response_read_clear[pre_start] ==
				    sim.cmd_clear_count,
				    "pre-CMD2 window was not captured after "
				    "the last status clear");
				check(sim.response_read_clear[fail_start] ==
				    sim.cmd_clear_count,
				    "failed-CMD2 window was not captured "
				    "before the post-failure clear");
			}
		}
		if (scenario_is(scenario, "cmd2-crc-unchanged")) {
			check(host.cmd1_response_valid == 1u,
			    "unchanged-window run lost the final CMD1 window");
			check(host.pre_cmd2_response_valid == 1u,
			    "unchanged-window run did not capture pre-CMD2");
			check(host.cmd1_response[0] ==
			    (GTA4L_EMMC_OCR_VALUE | 0x80000000u),
			    "unchanged-window CMD1 word 0 is not the OCR");
			check(host.cmd1_response[1] == 0u &&
			    host.cmd1_response[2] == 0u &&
			    host.cmd1_response[3] == 0u,
			    "unchanged-window CMD1 words 1..3 are not zero");
			check(host.pre_cmd2_response[0] ==
			    host.cmd1_response[0] &&
			    host.pre_cmd2_response[1] ==
			    host.cmd1_response[1] &&
			    host.pre_cmd2_response[2] ==
			    host.cmd1_response[2] &&
			    host.pre_cmd2_response[3] ==
			    host.cmd1_response[3],
			    "pre-CMD2 window changed without a CMD2 update");
			check(host.fail_response[0] ==
			    host.pre_cmd2_response[0] &&
			    host.fail_response[1] ==
			    host.pre_cmd2_response[1] &&
			    host.fail_response[2] ==
			    host.pre_cmd2_response[2] &&
			    host.fail_response[3] ==
			    host.pre_cmd2_response[3],
			    "failed window changed though the controller kept "
			    "the response");
		}
		if (scenario_is(scenario, "cmd2-crc-ocr-like")) {
			check(host.cmd1_response_valid == 1u,
			    "OCR-like run lost the final CMD1 window");
			check(host.pre_cmd2_response_valid == 1u,
			    "OCR-like run did not capture pre-CMD2");
			check(host.pre_cmd2_response[0] ==
			    (GTA4L_EMMC_OCR_VALUE | 0x80000000u) &&
			    host.pre_cmd2_response[1] == 0u &&
			    host.pre_cmd2_response[2] == 0u &&
			    host.pre_cmd2_response[3] == 0u,
			    "OCR-like pre-CMD2 window is not the CMD1 OCR");
			check(host.fail_response[0] == 0u &&
			    host.fail_response[1] == 0u &&
			    host.fail_response[2] == 0x80000000u &&
			    host.fail_response[3] == 0x00C0FF80u,
			    "OCR-like failed-command window was not captured");
			check(host.fail_response[2] !=
			    host.pre_cmd2_response[2] ||
			    host.fail_response[3] !=
			    host.pre_cmd2_response[3],
			    "rearranged window was not distinguished");
		}
		if (scenario_is(scenario, "cmd1-timeout-exhausted")) {
			check(host.fail_valid == 1,
			    "the final CMD1 timeout was not recorded");
			check(host.fail_index == GTA4L_EMMC_CMD1,
			    "exhausted CMD1 run did not capture CMD1");
			check(host.fail_command == 0x0102u,
			    "CMD1 encoded command mismatch");
			check(host.fail_error == 0u,
			    "timed-out CMD1 has a spurious error status");
			check(host.fail_step == GTA4L_EMMC_STEP_CMD0,
			    "CMD1 timeout step is not CMD0");
			check(host.cmd1_attempts ==
			    GTA4L_EMMC_CMD1_TIMEOUT_US /
			    GTA4L_EMMC_CMD1_ATTEMPT_US,
			    "exhausted CMD1 run did not use every attempt");
			check(host.cmd1_timeouts == host.cmd1_attempts,
			    "exhausted CMD1 run did not record every timeout");
			check(host.ocr == 0u,
			    "an unready card cached an OCR value");
			check(host.cmd1_response_valid == 0u,
			    "unreached CMD1 baseline was marked valid");
			check(host.pre_cmd2_response_valid == 0u,
			    "unreached CMD2 window was marked valid");
		}
		if (scenario_is(scenario, "clock-branch-apps-fail") ||
		    scenario_is(scenario, "clock-branch-ahb-fail")) {
			check(host.clocks_enabled == 0,
			    "a failed branch enable was reported as enabled");
			check(host.fail_valid == 0,
			    "a clock failure recorded a command failure");
			check(sim.card_clock_enabled == 0,
			    "card clock enabled after a failed branch enable");
			check(sim.sdhci_before_clocks == 0,
			    "SDHCI was accessed after a failed branch enable");
			if (scenario_is(scenario, "clock-branch-apps-fail")) {
				check(sim.apps_branch_enabled == 0,
				    "failed APPS branch was marked running");
			} else {
				check(sim.ahb_branch_enabled == 0,
				    "failed AHB branch was marked running");
			}
		}
		if (scenario_is(scenario, "cmd-crc")) {
			check(host.fail_index == GTA4L_EMMC_CMD2,
			    "CRC failure did not capture CMD2");
			check(host.fail_command == 0x0209u,
			    "CMD2 encoded command mismatch");
			check(host.fail_step == GTA4L_EMMC_STEP_CMD1,
			    "CMD2 failure step is not CMD1");
		}
		if (scenario_is(scenario, "cmd0-crc")) {
			check(host.fail_index == GTA4L_EMMC_CMD0,
			    "CRC failure did not capture CMD0");
			check(host.fail_command == 0x0000u,
			    "CMD0 encoded command mismatch");
			check(host.fail_step == GTA4L_EMMC_STEP_CARD_CLOCK,
			    "CMD0 failure step is not CARD_CLOCK");
		}
		if (scenario_is(scenario, "cmd1-crc")) {
			check(host.fail_index == GTA4L_EMMC_CMD1,
			    "CRC failure did not capture CMD1");
			check(host.fail_command == 0x0102u,
			    "CMD1 encoded command mismatch");
			check(host.fail_step == GTA4L_EMMC_STEP_CMD0,
			    "CMD1 failure step is not CMD0");
		}
		if (scenario_is(scenario, "cmd-index")) {
			check(host.fail_valid == 1,
			    "command-index failure was not captured");
			check(host.fail_index == GTA4L_EMMC_CMD3,
			    "command-index failure did not capture CMD3");
			check(host.fail_command == 0x031Au,
			    "CMD3 encoded command mismatch");
			check((host.fail_error &
			    GTA4L_EMMC_INT_ERR_CMD_INDEX) != 0,
			    "captured error is not CMD_INDEX");
			check(host.fail_step == GTA4L_EMMC_STEP_CMD2,
			    "CMD3 failure step is not CMD2");
		}
		if (scenario_is(scenario, "cmd-timeout")) {
			check(host.fail_valid == 1,
			    "command timeout was not captured");
			check(host.fail_index == GTA4L_EMMC_CMD0,
			    "timeout failure did not capture CMD0");
			check(host.fail_command == 0x0000u,
			    "timed-out CMD0 encoding mismatch");
			check(host.fail_error == 0u,
			    "timed-out CMD0 has a spurious error status");
			check(host.fail_step == GTA4L_EMMC_STEP_CARD_CLOCK,
			    "CMD0 timeout step is not CARD_CLOCK");
		}
		if (scenario_is(scenario, "data-crc-init")) {
			check(host.fail_valid == 1,
			    "data CRC failure was not captured");
			check(host.fail_index == GTA4L_EMMC_CMD8,
			    "data CRC failure did not capture CMD8");
			check(host.fail_command == 0x083Au,
			    "CMD8 encoded command mismatch");
			check((host.fail_error &
			    GTA4L_EMMC_INT_ERR_DATA_CRC) != 0,
			    "captured error is not DATA_CRC");
			check(host.fail_step == GTA4L_EMMC_STEP_TRAN,
			    "CMD8 failure step is not TRAN");
		}
		if (scenario_is(scenario, "data-timeout-init") ||
		    scenario_is(scenario, "no-tc-init") ||
		    scenario_is(scenario, "no-brr-init")) {
			check(host.fail_valid == 1,
			    "data timeout was not captured");
			check(host.fail_index == GTA4L_EMMC_CMD8,
			    "data timeout did not capture CMD8");
			check(host.fail_command == 0x083Au,
			    "timed-out CMD8 encoding mismatch");
			check(host.fail_error == 0u,
			    "timed-out CMD8 has a spurious error status");
			check(host.fail_step == GTA4L_EMMC_STEP_TRAN,
			    "CMD8 timeout step is not TRAN");
		}
		if (scenario_is(scenario, "card-not-ready") ||
		    scenario_is(scenario, "cmd3-error")) {
			check(host.fail_valid == 0,
			    "non-command failure recorded a command failure");
		}
		if (scenario_is(scenario, "card-not-ready")) {
			check(host.cmd1_response_valid == 0u,
			    "never-ready CMD1 baseline was marked valid");
			check(host.pre_cmd2_response_valid == 0u,
			    "never-ready run captured a pre-CMD2 window");
		}
		if (scenario_is(scenario, "cmd3-no-cc") ||
		    scenario_is(scenario, "cmd3-late-cc")) {
			check(host.fail_valid == 1,
			    "CMD3 timeout was not captured");
			check(host.fail_index == GTA4L_EMMC_CMD3,
			    "CMD3 timeout did not capture CMD3");
			check(host.fail_command == 0x031Au,
			    "timed-out CMD3 encoding mismatch");
			check(host.fail_error == 0u,
			    "timed-out CMD3 has a spurious error status");
			check(host.fail_step == GTA4L_EMMC_STEP_CMD2,
			    "CMD3 timeout step is not CMD2");
			check(host.cmd2_capture_valid == 1u,
			    "CMD3 timeout lost the CMD2 capture");
			check(host.pre_cmd3_capture_valid == 1u,
			    "CMD3 timeout did not capture pre-CMD3 state");
			check(host.poll_capture_valid == 1u,
			    "CMD3 timeout did not record the poll");
			check(host.poll_index == GTA4L_EMMC_CMD3,
			    "recorded poll is not for CMD3");
			check(host.poll_iterations ==
			    GTA4L_EMMC_CMD_TIMEOUT_US /
			    GTA4L_EMMC_POLL_STEP_US,
			    "CMD3 timeout poll did not run to exhaustion");
			check(host.poll_ticks ==
			    (uint64_t)host.poll_iterations *
			    GTA4L_EMMC_POLL_STEP_US,
			    "CMD3 poll tick count does not match the "
			    "simulated delays");
			check(host.timeout_capture_valid == 1u,
			    "CMD3 timeout did not capture fresh state");
			check(host.timeout_command == 0x031Au,
			    "timed-out CMD3 readback mismatch");
			check(host.timeout_argument ==
			    (GTA4L_EMMC_DEFAULT_RCA << 16),
			    "timed-out CMD3 argument readback mismatch");
			check(host.timeout_response_stable == 1u,
			    "post-timeout response window changed before the "
			    "clear");
		}
		if (scenario_is(scenario, "cmd3-no-cc")) {
			check((host.poll_first_normal &
			    GTA4L_EMMC_INT_CC) == 0,
			    "no-CC run saw a completion in the first sample");
			check((host.poll_last_normal &
			    GTA4L_EMMC_INT_CC) == 0,
			    "no-CC run saw a completion in the last sample");
			check((host.timeout_normal &
			    GTA4L_EMMC_INT_CC) == 0,
			    "no-CC run saw a completion after the timeout");
		}
		if (scenario_is(scenario, "cmd3-late-cc")) {
			check((host.poll_first_normal &
			    GTA4L_EMMC_INT_CC) == 0,
			    "late-CC run saw a completion in the first "
			    "sample");
			check((host.poll_last_normal &
			    GTA4L_EMMC_INT_CC) == 0,
			    "late-CC run saw a completion in the last "
			    "sample");
			check((host.timeout_normal &
			    GTA4L_EMMC_INT_CC) != 0,
			    "late-CC run did not see the post-timeout "
			    "completion");
		}
		if (scenario_is(scenario, "cmd7-tc-only") ||
		    scenario_is(scenario, "cmd7-fresh-window") ||
		    scenario_is(scenario, "cmd7-busy-error") ||
		    scenario_is(scenario, "cmd7-late-error") ||
		    scenario_is(scenario, "cmd7-terminal-error") ||
		    scenario_is(scenario, "cmd7-cc-only") ||
		    scenario_is(scenario, "cmd7-neither") ||
		    scenario_is(scenario, "cmd7-late-tc") ||
		    scenario_is(scenario, "cmd7-data-timeout-after-cc") ||
		    scenario_is(scenario, "cmd7-data-crc-after-cc") ||
		    scenario_is(scenario, "cmd7-trace-overflow") ||
		    scenario_is(scenario, "cmd7-trace-plateau") ||
		    scenario_is(scenario, "cmd7-trace-return")) {
			check(host.fail_valid == 1,
			    "CMD7 timeout was not captured");
			check(host.fail_index == GTA4L_EMMC_CMD7,
			    "CMD7 timeout did not capture CMD7");
			check(host.fail_command == 0x071Bu,
			    "timed-out CMD7 encoding mismatch");
			check(host.fail_argument ==
			    (GTA4L_EMMC_DEFAULT_RCA << 16),
			    "timed-out CMD7 argument mismatch");
			check(host.fail_step == GTA4L_EMMC_STEP_CMD9,
			    "CMD7 timeout step is not CMD9");
			check(host.cmd7_pre_capture_valid == 1u,
			    "CMD7 timeout did not capture pre-command state");
			check(host.cmd7_poll_capture_valid == 1u,
			    "CMD7 timeout did not record the poll");
			check(host.cmd7_term_capture_valid == 1u,
			    "CMD7 timeout did not capture terminal state");
			check(host.cmd7_term_command == 0x071Bu,
			    "terminal CMD7 readback mismatch");
			check(host.cmd7_term_argument ==
			    (GTA4L_EMMC_DEFAULT_RCA << 16),
			    "terminal CMD7 argument readback mismatch");
			check(sim.last_cmd == GTA4L_EMMC_CMD7,
			    "a later command followed the CMD7 failure");
			check(sim.cmd_count == 6u,
			    "CMD7 failure did not stop identification");
		}
		if (scenario_is(scenario, "cmd7-tc-only") ||
		    scenario_is(scenario, "cmd7-fresh-window")) {
			check(host.timeout_capture_valid == 1u,
			    "CMD7 timeout did not capture fresh state");
			check(host.timeout_index == GTA4L_EMMC_CMD7,
			    "CMD7 timeout capture names another command");
			check(host.cmd7_cc_valid == 0u,
			    "TC-only timeout observed a command completion");
			check(host.cmd7_tc_valid == 1u &&
			    host.cmd7_tc_iteration == 0u,
			    "TC-only timeout did not observe TC first");
			check((host.cmd7_poll_or_normal &
			    GTA4L_EMMC_INT_TC) != 0,
			    "TC-only poll mask lost the observed TC");
			check((host.cmd7_poll_or_normal &
			    GTA4L_EMMC_INT_CC) == 0,
			    "TC-only poll mask claims an observed CC");
			check(host.cmd7_poll_iterations ==
			    GTA4L_EMMC_CMD_TIMEOUT_US /
			    GTA4L_EMMC_POLL_STEP_US,
			    "TC-only poll did not run to exhaustion");
			check(host.cmd7_poll_ticks ==
			    (uint64_t)host.cmd7_poll_iterations *
			    GTA4L_EMMC_POLL_STEP_US,
			    "CMD7 poll tick count does not match the "
			    "simulated delays");
			check(host.cmd7_trace_count == 1u,
			    "TC-only run recorded a transition");
			check(host.cmd7_trace_overflow == 0u,
			    "TC-only trace overflowed");
			check(host.fail_error == 0u,
			    "TC-only timeout has a spurious error status");
			check(host.fail_normal == GTA4L_EMMC_INT_TC,
			    "TC-only failure status is not TC");
			check(sim.response_read_before_cc == 0,
			    "TC-only run read the response before CC");
		}
		if (scenario_is(scenario, "cmd7-tc-only")) {
			/* The retained window is equal before and after
			 * CMD7. That is an observation, not proof that the
			 * controller failed to update it. */
			check(host.cmd7_pre_response[0] ==
			    host.cmd7_term_response[0] &&
			    host.cmd7_pre_response[1] ==
			    host.cmd7_term_response[1] &&
			    host.cmd7_pre_response[2] ==
			    host.cmd7_term_response[2] &&
			    host.cmd7_pre_response[3] ==
			    host.cmd7_term_response[3],
			    "retained CMD7 window changed");
			check(host.timeout_response_stable == 1u,
			    "two post-timeout samples disagreed");
		}
		if (scenario_is(scenario, "cmd7-fresh-window")) {
			check(host.cmd7_term_response[0] == 0x40400CF6u &&
			    host.cmd7_term_response[1] == 0xDBFFEF0Fu &&
			    host.cmd7_term_response[2] == 0x5903FF00u &&
			    host.cmd7_term_response[3] == 0x00070000u,
			    "fresh CMD7 window was not captured");
			check(host.cmd7_pre_response[0] !=
			    host.cmd7_term_response[0] ||
			    host.cmd7_pre_response[1] !=
			    host.cmd7_term_response[1] ||
			    host.cmd7_pre_response[2] !=
			    host.cmd7_term_response[2] ||
			    host.cmd7_pre_response[3] !=
			    host.cmd7_term_response[3],
			    "fresh CMD7 window equals the retained window");
			/* Two agreeing post-timeout samples do not make the
			 * window stale; it differs from the pre-CMD7 window. */
			check(host.timeout_response_stable == 1u,
			    "two post-timeout samples disagreed");
		}
		if (scenario_is(scenario, "cmd7-busy-error")) {
			check((host.fail_error &
			    GTA4L_EMMC_INT_ERR_CMD_TIMEOUT) != 0,
			    "busy-phase error was not captured");
			check(host.cmd7_poll_iterations == 1u,
			    "busy-phase error was not seen on the first poll");
			check(host.cmd7_poll_ticks == 0u,
			    "busy-phase error advanced the poll clock");
			check(host.cmd7_cc_valid == 1u,
			    "busy-phase error run did not observe CC");
			check(host.cmd7_term_error ==
			    GTA4L_EMMC_INT_ERR_CMD_TIMEOUT,
			    "terminal sample lost the busy-phase error");
		}
		if (scenario_is(scenario, "cmd7-cc-only")) {
			check(host.cmd7_cc_valid == 1u,
			    "CC-only run did not observe CC");
			check(host.cmd7_tc_valid == 0u,
			    "CC-only run observed a busy completion");
			check(host.cmd7_poll_iterations ==
			    GTA4L_EMMC_CMD_TIMEOUT_US /
			    GTA4L_EMMC_POLL_STEP_US,
			    "CC-only run did not exhaust the budget");
			check(host.cmd7_poll_ticks ==
			    (uint64_t)host.cmd7_poll_iterations *
			    GTA4L_EMMC_POLL_STEP_US,
			    "CC-only tick count does not match the modeled "
			    "busy interval");
			check(host.fail_normal == GTA4L_EMMC_INT_CC,
			    "CC-only failure status is not CC");
			check(host.fail_error == 0u,
			    "CC-only timeout has a spurious error status");
			check(sim.cmd7_early_command == 0,
			    "CC-only run submitted a command before release");
		}
		if (scenario_is(scenario, "cmd7-neither")) {
			check(host.cmd7_cc_valid == 0u &&
			    host.cmd7_tc_valid == 0u,
			    "no-completion run observed an event");
			check(host.cmd7_poll_iterations ==
			    GTA4L_EMMC_CMD_TIMEOUT_US /
			    GTA4L_EMMC_POLL_STEP_US,
			    "no-completion run did not exhaust the budget");
			check(host.fail_normal == 0u,
			    "no-completion failure status is not clear");
		}
		if (scenario_is(scenario, "cmd7-late-tc")) {
			check(host.cmd7_cc_valid == 1u,
			    "late-TC run did not observe CC");
			check(host.cmd7_tc_valid == 0u,
			    "late-TC run observed TC in-budget");
			check((host.timeout_normal &
			    GTA4L_EMMC_INT_TC) != 0,
			    "late-TC run did not expose TC after the budget");
			check(host.cmd7_poll_iterations ==
			    GTA4L_EMMC_CMD_TIMEOUT_US /
			    GTA4L_EMMC_POLL_STEP_US,
			    "late-TC run did not exhaust the budget");
		}
		if (scenario_is(scenario, "cmd7-late-error")) {
			check((host.fail_error &
			    GTA4L_EMMC_INT_ERR_CMD_TIMEOUT) != 0,
			    "final-sample error was not mapped");
			check(host.cmd7_cc_valid == 1u &&
			    host.cmd7_tc_valid == 1u,
			    "late-error run lost an in-budget completion");
			check(host.cmd7_poll_iterations == 1u,
			    "late-error run polled past the first sample");
			check(host.cmd7_poll_ticks == 1u,
			    "late-error run did not advance the explicit "
			    "response-read latency");
			check((host.cmd7_term_error &
			    GTA4L_EMMC_INT_ERR_CMD_TIMEOUT) != 0,
			    "terminal sample lost the final error");
			check(sim.response_read_before_cc == 0,
			    "late-error run read the response before CC");
		}
		if (scenario_is(scenario, "cmd7-terminal-error")) {
			check((host.fail_error &
			    GTA4L_EMMC_INT_ERR_CMD_TIMEOUT) != 0,
			    "terminal-read error was not mapped");
			check(host.cmd7_cc_valid == 1u &&
			    host.cmd7_tc_valid == 1u,
			    "terminal-error run lost an in-budget completion");
			check(host.cmd7_poll_iterations == 1u,
			    "terminal-error run polled past the first sample");
			check(host.cmd7_poll_ticks == 1u,
			    "terminal-error run did not advance the explicit "
			    "response-read latency");
			check(host.cmd7_term_error == 0u,
			    "terminal capture saw an error before the "
			    "terminal reads");
			check(sim.cmd7_error_due == 1,
			    "terminal-read error never became due");
			check(sim.response_read_before_cc == 0,
			    "terminal-error run read the response before CC");
		}
		if (scenario_is(scenario, "cmd7-data-timeout-after-cc") ||
		    scenario_is(scenario, "cmd7-data-crc-after-cc")) {
			uint16_t expected_error =
			    scenario_is(scenario,
			    "cmd7-data-timeout-after-cc") ?
			    GTA4L_EMMC_INT_ERR_DATA_TIMEOUT :
			    GTA4L_EMMC_INT_ERR_DATA_CRC;

			check((host.fail_error & expected_error) != 0,
			    "post-CC data error was not preserved");
			check(host.cmd7_cc_valid == 1u,
			    "post-CC data error run lost CC");
			check(host.cmd7_tc_valid == 0u,
			    "post-CC data error run observed TC first");
			check(host.cmd7_poll_iterations == 6u,
			    "post-CC data error was not seen at 50 us");
			check(host.cmd7_poll_ticks == 50u,
			    "post-CC data error poll ticks are not 50 us");
			check((host.cmd7_term_error & expected_error) != 0,
			    "terminal sample lost the post-CC data error");
			check(sim.response_read_before_cc == 0,
			    "response read before CC in a data-error run");
			check(sim.cmd7_early_command == 0,
			    "a command was submitted after the data error");
		}
		if (scenario_is(scenario, "cmd7-trace-overflow")) {
			check(host.cmd7_trace_count ==
			    GTA4L_EMMC_CMD7_TRACE_ENTRIES,
			    "bounded trace did not fill");
			check(host.cmd7_trace_overflow ==
			    (GTA4L_EMMC_CMD_TIMEOUT_US /
			    GTA4L_EMMC_POLL_STEP_US) - 4u,
			    "overflow count is not the number of observed "
			    "changes after the first four entries");
			check(host.cmd7_trace[0].normal ==
			    GTA4L_EMMC_INT_BRR &&
			    host.cmd7_trace[1].normal == 0u &&
			    host.cmd7_trace[2].normal ==
			    GTA4L_EMMC_INT_BRR &&
			    host.cmd7_trace[3].normal == 0u,
			    "alternating trace first four entries changed");
			check(host.cmd7_cc_valid == 0u,
			    "overflow run observed a command completion");
		}
		if (scenario_is(scenario, "cmd7-trace-plateau")) {
			check(host.cmd7_trace_count ==
			    GTA4L_EMMC_CMD7_TRACE_ENTRIES,
			    "plateau trace did not fill");
			check(host.cmd7_trace_overflow == 4u,
			    "plateau trace did not count exactly the four "
			    "observed changes after the store filled");
			check(host.cmd7_trace[0].normal == 0u &&
			    host.cmd7_trace[1].normal ==
			    GTA4L_EMMC_INT_BRR &&
			    host.cmd7_trace[2].normal == 0u &&
			    host.cmd7_trace[3].normal ==
			    GTA4L_EMMC_INT_BRR,
			    "plateau trace first four entries changed");
			check(host.cmd7_trace[0].iteration == 0u &&
			    host.cmd7_trace[1].iteration == 1u &&
			    host.cmd7_trace[2].iteration == 2u &&
			    host.cmd7_trace[3].iteration == 3u,
			    "plateau trace iterations changed");
			check(host.fail_normal == GTA4L_EMMC_INT_BRR,
			    "plateau timeout did not end at the scripted "
			    "plateau");
		}
		if (scenario_is(scenario, "cmd7-trace-return")) {
			check(host.cmd7_trace_count ==
			    GTA4L_EMMC_CMD7_TRACE_ENTRIES,
			    "return trace did not fill");
			check(host.cmd7_trace_overflow == 4u,
			    "return trace did not count the transition back "
			    "to the last stored state");
			check(host.cmd7_trace[0].normal ==
			    GTA4L_EMMC_INT_BRR &&
			    host.cmd7_trace[1].normal == 0u &&
			    host.cmd7_trace[2].normal ==
			    GTA4L_EMMC_INT_BRR &&
			    host.cmd7_trace[3].normal == 0u,
			    "return trace first four entries changed");
			check(host.cmd7_trace[0].iteration == 0u &&
			    host.cmd7_trace[1].iteration == 1u &&
			    host.cmd7_trace[2].iteration == 2u &&
			    host.cmd7_trace[3].iteration == 3u,
			    "return trace iterations changed");
			check(host.fail_normal == 0u,
			    "return timeout did not end at the scripted "
			    "plateau");
		}
	}

	if (failures != 0) {
		return 1;
	}
	printf("PASS %s\n", scenario);
	return 0;
}
