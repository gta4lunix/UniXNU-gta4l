/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Portable gta4l WCN3990 control-plane core.
 *
 * No IOKit, kernel or hardware access lives here. The host tests compile
 * this file with ASan/UBSan; the kernel adapter supplies MMIO/DMA and the
 * boot-argument gate. All multi-byte protocol fields are little-endian.
 */
#ifndef GTA4L_WIFI_CORE_H
#define GTA4L_WIFI_CORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum gta4l_wifi_status {
	GTA4L_WIFI_OK = 0,
	GTA4L_WIFI_ABSENT = 1,
	GTA4L_WIFI_FORMAT = 2,
	GTA4L_WIFI_BOUNDS = 3,
	GTA4L_WIFI_IO = 4,
	GTA4L_WIFI_REMOTE = 5,
	GTA4L_WIFI_UNSUPPORTED = 6,
	GTA4L_WIFI_MISMATCH = 7,
	GTA4L_WIFI_AGAIN = 8
};

/* SM6115 / gta4l WCN3990 board contract (stock DT and mainline sm6115). */
#define GTA4L_WIFI_WLAN_BASE 0x0c800000u
#define GTA4L_WIFI_WLAN_SIZE 0x00800000u
#define GTA4L_WIFI_CE_OFFSET 0x00240000u
#define GTA4L_WIFI_CE_STRIDE 0x00001000u
#define GTA4L_WIFI_CE_COUNT 12u
#define GTA4L_WIFI_CE_WRAPPER_OFFSET 0x0024c000u
#define GTA4L_WIFI_SMMU_BASE 0x0c600000u
#define GTA4L_WIFI_SMMU_SIZE 0x00080000u
#define GTA4L_WIFI_SMMU_TCU_BASE 0x0c782000u
#define GTA4L_WIFI_SMMU_SID 0x01a0u
#define GTA4L_WIFI_SMMU_SID_MASK 0x0001u
#define GTA4L_WIFI_SMMU_IOVA_BASE 0xa0000000u
#define GTA4L_WIFI_SMMU_IOVA_SIZE 0x10000000u
#define GTA4L_WIFI_SMMU_DMA_MAX_BYTES 0x00800000u
#define GTA4L_WIFI_SMMU_PAGE_SIZE 4096u
#define GTA4L_WIFI_SMMU_L3_PAGES 4u

/* qsmmu-v500 global/context-bank registers used by the read-only scan. */
#define GTA4L_WIFI_SMMU_REG_SCR0 0x0000u
#define GTA4L_WIFI_SMMU_REG_ID0 0x0020u
#define GTA4L_WIFI_SMMU_REG_ID1 0x0024u
#define GTA4L_WIFI_SMMU_REG_ID2 0x0028u
#define GTA4L_WIFI_SMMU_REG_GFSR 0x0048u
#define GTA4L_WIFI_SMMU_REG_GFSYNR0 0x0050u
#define GTA4L_WIFI_SMMU_GFSR_USF (1u << 1)
#define GTA4L_WIFI_SMMU_REG_SMR(index) (0x0800u + ((index) << 2))
#define GTA4L_WIFI_SMMU_REG_S2CR(index) (0x0c00u + ((index) << 2))
#define GTA4L_WIFI_SMMU_SCR0_CLIENTPD (1u << 0)
#define GTA4L_WIFI_SMMU_SCR0_USFCFG (1u << 10)
#define GTA4L_WIFI_SMMU_ID0_NUMSMRG_MASK 0xffu
#define GTA4L_WIFI_SMMU_ID1_PAGESIZE (1u << 31)
#define GTA4L_WIFI_SMMU_ID1_NUMPAGENDXB_SHIFT 28
#define GTA4L_WIFI_SMMU_ID1_NUMPAGENDXB_MASK 0x7u
#define GTA4L_WIFI_SMMU_ID1_NUMCB_MASK 0xffu
#define GTA4L_WIFI_SMMU_SMR_VALID (1u << 31)
#define GTA4L_WIFI_SMMU_SMR_ID_MASK 0xffffu
#define GTA4L_WIFI_SMMU_SMR_MASK_SHIFT 16
#define GTA4L_WIFI_SMMU_S2CR_CBNDX_MASK 0xffu
#define GTA4L_WIFI_SMMU_S2CR_TYPE_SHIFT 16
#define GTA4L_WIFI_SMMU_S2CR_TYPE_MASK 0x3u
#define GTA4L_WIFI_SMMU_TYPE_TRANSLATE 0u
#define GTA4L_WIFI_SMMU_TYPE_BYPASS 1u
#define GTA4L_WIFI_SMMU_TYPE_FAULT 2u
#define GTA4L_WIFI_SMMU_MAX_STREAMS 128u
#define GTA4L_WIFI_SMMU_MAX_CB 128u
#define GTA4L_WIFI_SMMU_GR1_CBAR(cb) ((cb) << 2)
#define GTA4L_WIFI_SMMU_GR1_CBA2R(cb) (0x0800u + ((cb) << 2))
#define GTA4L_WIFI_SMMU_CBAR_TYPE_SHIFT 16
#define GTA4L_WIFI_SMMU_CBAR_TYPE_MASK 0x3u
#define GTA4L_WIFI_SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS 1u
#define GTA4L_WIFI_SMMU_CB_SCTLR 0x0000u
#define GTA4L_WIFI_SMMU_CB_TCR2 0x0010u
#define GTA4L_WIFI_SMMU_CB_TTBR0 0x0020u
#define GTA4L_WIFI_SMMU_CB_TTBR1 0x0028u
#define GTA4L_WIFI_SMMU_CB_TCR 0x0030u
#define GTA4L_WIFI_SMMU_CB_MAIR0 0x0038u
#define GTA4L_WIFI_SMMU_CB_MAIR1 0x003cu
#define GTA4L_WIFI_SMMU_CB_FSR 0x0058u
#define GTA4L_WIFI_SMMU_CB_FAR 0x0060u
#define GTA4L_WIFI_SMMU_CB_FSYNR0 0x0068u
#define GTA4L_WIFI_SMMU_SCTLR_M (1u << 0)
#define GTA4L_WIFI_SMMU_FSR_FAULT 0xc00001feu

/* SMEM v12 GLINK native-transport descriptor (item 478). */
#define GTA4L_WIFI_GLINK_DESC_BYTES 16u

/* Qualcomm SCM/PAS SMCCC encodings (ARM64 SiP owner, host-tested). */
#define GTA4L_WIFI_SCM_OWNER_SIP 2u
#define GTA4L_WIFI_SCM_SMC64 (1ull << 30)
#define GTA4L_WIFI_SCM_FAST_CALL (1ull << 31)
#define GTA4L_WIFI_SCM_SVC_INFO 0x06u
#define GTA4L_WIFI_SCM_SVC_PIL 0x02u
#define GTA4L_WIFI_SCM_SVC_MP 0x0cu
#define GTA4L_WIFI_SCM_INFO_IS_CALL_AVAIL 0x01u
#define GTA4L_WIFI_SCM_PAS_IS_SUPPORTED 0x07u
#define GTA4L_WIFI_SCM_PAS_AUTH_AND_RESET 0x05u
#define GTA4L_WIFI_SCM_MP_SHM_BRIDGE_ENABLE 0x1cu
#define GTA4L_WIFI_SCM_MP_ASSIGN 0x16u
#define GTA4L_WIFI_VMID_HLOS 3u
#define GTA4L_WIFI_VMID_MSS_MSA 15u
#define GTA4L_WIFI_VMID_NAV 43u
#define GTA4L_WIFI_SCM_PERM_RW 6u
#define GTA4L_WIFI_SCM_INTERRUPTED 1
#define GTA4L_WIFI_SCM_WAITQ_SLEEP 2
#define GTA4L_WIFI_SCM_BUSY (-12)

#define GTA4L_WIFI_SMEM_BASE 0x46000000u
#define GTA4L_WIFI_SMEM_SIZE 0x00200000u
#define GTA4L_WIFI_SMEM_TOC_SIZE 4096u
#define GTA4L_WIFI_SMEM_HOST_APPS 0x0000u
#define GTA4L_WIFI_SMEM_HOST_MODEM 0x0001u
#define GTA4L_WIFI_SMEM_HOST_GLOBAL 0xfffeu
#define GTA4L_WIFI_SMP2P_ITEM_IN 435u
#define GTA4L_WIFI_SMP2P_ITEM_OUT 428u
#define GTA4L_WIFI_GLINK_ITEM_DESC 478u
#define GTA4L_WIFI_GLINK_ITEM_TX 479u
#define GTA4L_WIFI_GLINK_ITEM_RX 480u
#define GTA4L_WIFI_MSA_BASE 0x51900000u
#define GTA4L_WIFI_MSA_SIZE 0x00100000u
#define GTA4L_WIFI_MODEM_REGION_BASE 0x4ab00000u
#define GTA4L_WIFI_MODEM_REGION_SIZE 0x06900000u
#define GTA4L_WIFI_MPSS_PAS_ID 4u

#define GTA4L_WIFI_RPM_MSG_RAM_BASE 0x045f0000u
#define GTA4L_WIFI_RPM_MSG_RAM_SIZE 0x00007000u
#define GTA4L_WIFI_APCS_GLB_BASE 0x0f111000u
#define GTA4L_WIFI_RPM_GLINK_CHANNEL 0u
#define GTA4L_WIFI_MPSS_GLINK_CHANNEL 12u
#define GTA4L_WIFI_SMP2P_GLINK_CHANNEL 14u
#define GTA4L_WIFI_RPM_SERVICE_REQUEST 0x00716572u /* "req\0" */

#define GTA4L_WIFI_RPM_RES_MISC_CLK 0x306b6c63u
#define GTA4L_WIFI_RPM_RES_MEM_CLK 0x326b6c63u
#define GTA4L_WIFI_RPM_RES_BUS_CLK 0x316b6c63u
#define GTA4L_WIFI_RPM_RES_CLK_BUF_A 0x616b6c63u
#define GTA4L_WIFI_RPM_RES_LDOA 0x616f646cu
#define GTA4L_WIFI_RPM_RES_RWCX 0x78637772u
#define GTA4L_WIFI_RPM_RES_MMAXI_CLK 0x69786d6du
#define GTA4L_WIFI_RPM_RES_QUP_CLK 0x00707571u
#define GTA4L_WIFI_RPM_RES_IPA_CLK 0x00617069u
#define GTA4L_WIFI_RPM_RES_CE_CLK 0x00006563u
#define GTA4L_WIFI_RPM_RES_ID_XO 0u
#define GTA4L_WIFI_RPM_RES_ID_QDSS 1u
#define GTA4L_WIFI_RPM_RES_ID_CX 0u
#define GTA4L_WIFI_RPM_RES_ID_BIMC 0u
#define GTA4L_WIFI_RPM_RES_ID_SCALING 2u
#define GTA4L_WIFI_RPM_RES_ID_SNOC_PERIPH 0u
#define GTA4L_WIFI_RPM_RES_ID_CNOC 1u
#define GTA4L_WIFI_RPM_RES_ID_SNOC 2u
#define GTA4L_WIFI_RPM_RES_ID_SNOC_LPASS 5u
#define GTA4L_WIFI_RPM_RES_ID_MMNRT 0u
#define GTA4L_WIFI_RPM_RES_ID_MMRT 1u
#define GTA4L_WIFI_RPM_RES_ID_QUP 0u
#define GTA4L_WIFI_RPM_RES_ID_IPA 0u
#define GTA4L_WIFI_RPM_RES_ID_CE 0u
#define GTA4L_WIFI_RPM_RATE_MAX 2147483u /* INT_MAX/1000 truncated; gpu182 value, vendor rounds to 2147484 */
#define GTA4L_WIFI_RPM_DDR_MAX_KHZ 1804800u
#define GTA4L_WIFI_RPM_LDO_L8 8u
#define GTA4L_WIFI_RPM_LDO_L16 16u
#define GTA4L_WIFI_RPM_LDO_L17 17u
#define GTA4L_WIFI_RPM_LDO_L23 23u
#define GTA4L_WIFI_RPM_KEY_SWEN 0x6e657773u
#define GTA4L_WIFI_RPM_KEY_UV 0x00007675u
#define GTA4L_WIFI_RPM_KEY_MA 0x0000616du
#define GTA4L_WIFI_RPM_KEY_RATE 0x007a484bu
#define GTA4L_WIFI_RPM_KEY_ENABLE 0x62616e45u
#define GTA4L_WIFI_RPM_KEY_LEVEL 0x6c766c76u
#define GTA4L_WIFI_RPM_STATE_ACTIVE 0u
#define GTA4L_WIFI_RPM_STATE_SLEEP 1u
#define GTA4L_WIFI_RPM_MAX_PACKET 256u
#define GTA4L_WIFI_RPM_MAX_VALUES 8u
#define GTA4L_WIFI_RPM_TOC_SIZE 256u
#define GTA4L_WIFI_RPM_TOC_MAGIC 0x67727430u
#define GTA4L_WIFI_RPM_TX_FIFO_ID 0x61703272u
#define GTA4L_WIFI_RPM_RX_FIFO_ID 0x72326170u
#define GTA4L_WIFI_RPM_GLINK_LCID 1u
#define GTA4L_WIFI_RPM_GLINK_MAX_PACKET 256u
#define GTA4L_WIFI_RPM_GLINK_RX_MAX 256u
#define GTA4L_WIFI_RPM_MSG_TYPE_ERR 0x00727265u
#define GTA4L_WIFI_RPM_MSG_TYPE_MSG_ID 0x2367736du
#define GTA4L_WIFI_RPM_LEVEL_CX 416u

/* W2 firmware, MDT and SMP2P constants. */
#define GTA4L_WIFI_SECTOR_BYTES 512u
#define GTA4L_WIFI_GPT_MAX_ENTRIES 4096u
#define GTA4L_WIFI_FAT_MAX_PATH_COMPONENTS 12u
#define GTA4L_WIFI_FAT_CACHE_BYTES 512u
#define GTA4L_WIFI_MDT_MAX_SEGMENTS 64u
#define GTA4L_WIFI_MDT_RELOCATABLE 0x08000000u
#define GTA4L_WIFI_MDT_TYPE_MASK 0x07000000u
#define GTA4L_WIFI_MDT_TYPE_HASH 0x02000000u
#define GTA4L_WIFI_SMP2P_MAX_ENTRIES 16u
#define GTA4L_WIFI_SMP2P_ITEM_BYTES \
	(20u + 20u * GTA4L_WIFI_SMP2P_MAX_ENTRIES)
#define GTA4L_WIFI_SMP2P_VERSION 1u
#define GTA4L_WIFI_SMP2P_FEATURE_SSR_ACK 1u
#define GTA4L_WIFI_SCM_PAS_INIT_IMAGE 0x01u
#define GTA4L_WIFI_SCM_PAS_MEM_SETUP 0x02u

/* GLINK memory-channel message commands (8-byte header). */
#define GTA4L_WIFI_GLINK_CMD_VERSION 0u
#define GTA4L_WIFI_GLINK_CMD_VERSION_ACK 1u
#define GTA4L_WIFI_GLINK_CMD_OPEN 2u
#define GTA4L_WIFI_GLINK_CMD_CLOSE 3u
#define GTA4L_WIFI_GLINK_CMD_OPEN_ACK 4u
#define GTA4L_WIFI_GLINK_CMD_INTENT 5u
#define GTA4L_WIFI_GLINK_CMD_RX_DONE 6u
#define GTA4L_WIFI_GLINK_CMD_RX_INTENT_REQ 7u
#define GTA4L_WIFI_GLINK_CMD_RX_INTENT_REQ_ACK 8u
#define GTA4L_WIFI_GLINK_CMD_TX_DATA 9u
#define GTA4L_WIFI_GLINK_CMD_CLOSE_ACK 11u
#define GTA4L_WIFI_GLINK_CMD_TX_DATA_CONT 12u
#define GTA4L_WIFI_GLINK_CMD_READ_NOTIF 13u
#define GTA4L_WIFI_GLINK_CMD_RX_DONE_W_REUSE 14u
#define GTA4L_WIFI_GLINK_CMD_SIGNALS 15u
#define GTA4L_WIFI_GLINK_VERSION 1u
#define GTA4L_WIFI_GLINK_HEADER_SIZE 8u

/* QRTR v1 routing header (32 bytes) and control packet (20 bytes). */
#define GTA4L_WIFI_QRTR_VERSION 1u
#define GTA4L_WIFI_QRTR_HEADER_SIZE 32u
#define GTA4L_WIFI_QRTR_CTRL_SIZE 20u
#define GTA4L_WIFI_QRTR_PORT_CTRL 0xfffffffeu
#define GTA4L_WIFI_QRTR_NODE_BCAST 0xffffffffu
#define GTA4L_WIFI_QRTR_TYPE_DATA 1u
#define GTA4L_WIFI_QRTR_TYPE_HELLO 2u
#define GTA4L_WIFI_QRTR_TYPE_BYE 3u
#define GTA4L_WIFI_QRTR_TYPE_NEW_SERVER 4u
#define GTA4L_WIFI_QRTR_TYPE_DEL_SERVER 5u
#define GTA4L_WIFI_QRTR_TYPE_DEL_CLIENT 6u
#define GTA4L_WIFI_QRTR_TYPE_RESUME_TX 7u
#define GTA4L_WIFI_QRTR_TYPE_EXIT 8u
#define GTA4L_WIFI_QRTR_TYPE_PING 9u
#define GTA4L_WIFI_QRTR_TYPE_NEW_LOOKUP 10u
#define GTA4L_WIFI_QRTR_TYPE_DEL_LOOKUP 11u
#define GTA4L_WIFI_QRTR_LOCAL_NODE 1u

/* QMI and WLFW service. */
#define GTA4L_WIFI_QMI_HEADER_SIZE 7u
#define GTA4L_WIFI_QMI_REQUEST 0u
#define GTA4L_WIFI_QMI_RESPONSE 2u
#define GTA4L_WIFI_QMI_INDICATION 4u
#define GTA4L_WIFI_QMI_RESULT_SUCCESS 0u
#define GTA4L_WIFI_WLFW_SERVICE 0x45u
#define GTA4L_WIFI_WLFW_VERSION 1u
#define GTA4L_WIFI_SERVLOC_SERVICE 0x40u
#define GTA4L_WIFI_SERVLOC_VERSION 0x101u
#define GTA4L_WIFI_SERVLOC_GET_DOMAIN_LIST 0x21u
#define GTA4L_WIFI_SERVLOC_PFR 0x24u
#define GTA4L_WIFI_TFTP_SERVICE 4096u
#define GTA4L_WIFI_TFTP_VERSION 1u
#define GTA4L_WIFI_RMTFS_SERVICE 14u
#define GTA4L_WIFI_WLFW_CLIENT_ID 0x4b4e454cu
#define GTA4L_WIFI_WLFW_MAX_DATA 6144u
#define GTA4L_WIFI_WLFW_MAX_CE 12u
#define GTA4L_WIFI_WLFW_MAX_SVC 24u
#define GTA4L_WIFI_WLFW_MAX_SHADOW 24u
#define GTA4L_WIFI_WLFW_MAX_SHADOW_V2 36u

#define GTA4L_WIFI_WLFW_IND_REGISTER_REQ 0x0020u
#define GTA4L_WIFI_WLFW_FW_READY_IND 0x0021u
#define GTA4L_WIFI_WLFW_WLAN_MODE_REQ 0x0022u
#define GTA4L_WIFI_WLFW_WLAN_CFG_REQ 0x0023u
#define GTA4L_WIFI_WLFW_CAP_REQ 0x0024u
#define GTA4L_WIFI_WLFW_BDF_DOWNLOAD_REQ 0x0025u
#define GTA4L_WIFI_WLFW_CAL_REPORT_REQ 0x0026u
#define GTA4L_WIFI_WLFW_MSA_READY_IND 0x002bu
#define GTA4L_WIFI_WLFW_MSA_INFO_REQ 0x002du
#define GTA4L_WIFI_WLFW_HOST_CAP_REQ 0x0034u
#define GTA4L_WIFI_WLFW_MSA_READY_REQ 0x002eu
#define GTA4L_WIFI_WLFW_FW_READY_FLAG 0x02u
#define GTA4L_WIFI_WLFW_MSA_READY_FLAG 0x04u
#define GTA4L_WIFI_WLFW_MODE_MISSION 0u
#define GTA4L_WIFI_WLFW_MODE_OFF 4u
#define GTA4L_WIFI_QMI_ERR_MALFORMED_MSG 0x5au
#define GTA4L_WIFI_QMI_ERR_NOT_SUPPORTED 0x5eu

/* rmtfs QMI service 14 and GLINK native transport. */
#define GTA4L_WIFI_GLINK_FIFO_BYTES 16384u
#define GTA4L_WIFI_GLINK_FEATURE_REUSE 1u
#define GTA4L_WIFI_GLINK_LCID 1u
#define GTA4L_WIFI_GLINK_MAX_LOCAL_INTENTS 8u
#define GTA4L_WIFI_GLINK_MAX_REMOTE_INTENTS 16u
#define GTA4L_WIFI_RMTFS_CMD_OPEN 1u
#define GTA4L_WIFI_RMTFS_CMD_CLOSE 2u
#define GTA4L_WIFI_RMTFS_CMD_RW_IOVEC 3u
#define GTA4L_WIFI_RMTFS_CMD_ALLOC_BUFF 4u
#define GTA4L_WIFI_RMTFS_CMD_GET_DEV_ERROR 5u
#define GTA4L_WIFI_RMTFS_MAX_FILES 4u
#define GTA4L_WIFI_RMTFS_SECTOR_BYTES 512u
#define GTA4L_WIFI_RMTFS_MAX_REQUEST 2048u

/* ---- SMEM v12 restricted parser --------------------------------------- */
struct gta4l_wifi_smem_reader {
	void *context;
	uint32_t bytes;
	/* Return zero on success, nonzero on I/O failure. Only called inside
	 * the reader's advertised byte span. */
	int (*read)(void *context, uint32_t offset, void *destination,
	    uint32_t bytes);
};

struct gta4l_wifi_smem_partition {
	uint32_t offset;
	uint32_t bytes;
	uint32_t uncached;
	uint32_t cached;
	uint32_t cacheline;
	uint16_t host0;
	uint16_t host1;
};

struct gta4l_wifi_smem_layout {
	struct gta4l_wifi_smem_partition modem;
	struct gta4l_wifi_smem_partition global;
	uint32_t count;
	uint8_t has_modem;
	uint8_t has_global;
};

struct gta4l_wifi_smem_item {
	uint32_t offset;
	uint32_t bytes;
};

/* Parse only the global and APPS<->MODEM partitions from $TOC. Protected
 * partitions (ADSP, SLPI, CDSP and every other host pair) are skipped
 * without reading their payload or headers. */
int gta4l_wifi_smem_parse_layout(const struct gta4l_wifi_smem_reader *reader,
    struct gta4l_wifi_smem_layout *layout);

/* Find an item in a selected partition. Only host pairs
 * GLOBAL<->GLOBAL and APPS<->MODEM are accepted in either order; any other
 * pair returns GTA4L_WIFI_UNSUPPORTED before touching the reader. */
int gta4l_wifi_smem_find_item(const struct gta4l_wifi_smem_reader *reader,
    const struct gta4l_wifi_smem_layout *layout, uint16_t host0,
    uint16_t host1, uint16_t item, struct gta4l_wifi_smem_item *found);

struct gta4l_wifi_smp2p_state {
	uint32_t version;
	uint32_t features;
	uint32_t flags;
	uint32_t state;
	uint16_t valid;
	uint8_t has_slave;
};

int gta4l_wifi_smp2p_parse_inbound(
    const struct gta4l_wifi_smem_reader *reader,
    const struct gta4l_wifi_smem_item *item,
    struct gta4l_wifi_smp2p_state *state);

/* ---- RPM-GLINK request serialization ---------------------------------- */
struct gta4l_wifi_rpm_value {
	uint32_t key;
	uint32_t value;
};

/* Build a complete rpm_requests packet: 8-byte qcom_rpm_header, 20-byte
 * qcom_rpm_request and count 12-byte little-endian key/nbytes/value TLVs.
 * The wire packet must stay below 256 bytes. Returns the packet length or
 * zero on invalid input. */
size_t gta4l_wifi_rpm_build(uint8_t *out, size_t capacity,
    uint32_t msg_id, uint32_t state_flags, uint32_t resource_type,
    uint32_t resource_id, const struct gta4l_wifi_rpm_value *values,
    size_t count);

/* ---- GLINK / QRTR / QMI framing --------------------------------------- */
struct gta4l_wifi_glink_header {
	uint16_t cmd;
	uint16_t param1;
	uint32_t param2;
};

size_t gta4l_wifi_glink_build(uint8_t *out, size_t capacity,
    const struct gta4l_wifi_glink_header *header);
int gta4l_wifi_glink_parse(const uint8_t *data, size_t length,
    struct gta4l_wifi_glink_header *header, const uint8_t **payload,
    size_t *payload_length);

struct gta4l_wifi_qrtr_header {
	uint32_t type;
	uint32_t src_node;
	uint32_t src_port;
	uint32_t confirm_rx;
	uint32_t size;
	uint32_t dst_node;
	uint32_t dst_port;
};

/* Build a padded QRTR v1 packet. payload may be NULL only when payload_length
 * is zero. capacity must hold 32 + ALIGN(payload_length, 4). Returns the
 * padded wire length or zero. */
size_t gta4l_wifi_qrtr_build(uint8_t *out, size_t capacity,
    const struct gta4l_wifi_qrtr_header *header, const uint8_t *payload,
    size_t payload_length);
int gta4l_wifi_qrtr_parse(const uint8_t *data, size_t length,
    struct gta4l_wifi_qrtr_header *header, const uint8_t **payload,
    size_t *payload_length);

/* Parse a QRTR control name-service server record (NEW_SERVER or DEL_SERVER).
 * Sets *up to 1 for NEW_SERVER and 0 for DEL_SERVER. */
int gta4l_wifi_qrtr_parse_server(const uint8_t *data, size_t length,
    uint32_t *service, uint32_t *version, uint32_t *instance,
    uint32_t *node, uint32_t *port, int *up);

struct gta4l_wifi_qmi_message {
	uint8_t type;
	uint16_t transaction;
	uint16_t message_id;
	uint16_t length;
	const uint8_t *tlvs;
};

struct gta4l_wifi_qmi_builder {
	uint8_t *data;
	size_t capacity;
	size_t used;
	int error;
};

void gta4l_wifi_qmi_begin(struct gta4l_wifi_qmi_builder *builder,
    uint8_t *data, size_t capacity, uint8_t type, uint16_t transaction,
    uint16_t message_id);
void gta4l_wifi_qmi_add_tlv(struct gta4l_wifi_qmi_builder *builder,
    uint8_t tag, const uint8_t *data, uint16_t length);
void gta4l_wifi_qmi_add_u8(struct gta4l_wifi_qmi_builder *builder,
    uint8_t tag, uint8_t value);
void gta4l_wifi_qmi_add_u16(struct gta4l_wifi_qmi_builder *builder,
    uint8_t tag, uint16_t value);
void gta4l_wifi_qmi_add_u32(struct gta4l_wifi_qmi_builder *builder,
    uint8_t tag, uint32_t value);
void gta4l_wifi_qmi_add_u64(struct gta4l_wifi_qmi_builder *builder,
    uint8_t tag, uint64_t value);
size_t gta4l_wifi_qmi_finish(struct gta4l_wifi_qmi_builder *builder);

int gta4l_wifi_qmi_parse(const uint8_t *data, size_t length,
    struct gta4l_wifi_qmi_message *message);
int gta4l_wifi_qmi_tlv(const struct gta4l_wifi_qmi_message *message,
    uint8_t tag, const uint8_t **data, uint16_t *length);
int gta4l_wifi_qmi_response(const struct gta4l_wifi_qmi_message *message,
    uint16_t transaction, uint16_t message_id, uint16_t *remote_error);

/* ---- WLFW request builders and parsers -------------------------------- */
size_t gta4l_wifi_wlfw_ind_register(uint8_t *out, size_t capacity,
    uint16_t transaction, uint32_t client_id, int fw_ready_enable,
    int msa_ready_enable, int pin_connect_enable);
size_t gta4l_wifi_wlfw_host_cap(uint8_t *out, size_t capacity,
    uint16_t transaction, uint32_t daemon_support);
size_t gta4l_wifi_wlfw_msa_info(uint8_t *out, size_t capacity,
    uint16_t transaction, uint64_t base, uint32_t size);
size_t gta4l_wifi_wlfw_msa_ready(uint8_t *out, size_t capacity,
    uint16_t transaction);
size_t gta4l_wifi_wlfw_bdf_download(uint8_t *out, size_t capacity,
    uint16_t transaction, uint32_t total_size, uint32_t segment_id,
    const uint8_t *data, uint32_t length, int end);
size_t gta4l_wifi_wlfw_wlan_mode(uint8_t *out, size_t capacity,
    uint16_t transaction, uint32_t mode, int have_hw_debug,
    uint8_t hw_debug);

struct gta4l_wifi_ce_tgt_cfg {
	uint32_t pipe_num;
	uint32_t pipe_dir;
	uint32_t nentries;
	uint32_t nbytes_max;
	uint32_t flags;
};

struct gta4l_wifi_ce_svc_cfg {
	uint32_t service_id;
	uint32_t pipe_dir;
	uint32_t pipe_num;
};

struct gta4l_wifi_shadow_reg {
	uint16_t id;
	uint16_t offset;
};

struct gta4l_wifi_wlan_cfg {
	const struct gta4l_wifi_ce_tgt_cfg *tgt;
	size_t tgt_count;
	const struct gta4l_wifi_ce_svc_cfg *svc;
	size_t svc_count;
	const struct gta4l_wifi_shadow_reg *shadow;
	size_t shadow_count;
	const uint32_t *shadow_v2;
	size_t shadow_v2_count;
};

size_t gta4l_wifi_wlfw_wlan_cfg(uint8_t *out, size_t capacity,
    uint16_t transaction, const struct gta4l_wifi_wlan_cfg *config);

struct gta4l_wifi_capability {
	uint8_t chip_info_valid;
	uint8_t board_info_valid;
	uint8_t soc_info_valid;
	uint8_t fw_version_valid;
	uint8_t fw_build_id_valid;
	uint8_t num_macs_valid;
	uint32_t chip_id;
	uint32_t chip_family;
	uint32_t board_id;
	uint32_t soc_id;
	uint32_t fw_version;
	uint8_t num_macs;
	char fw_build_timestamp[33];
	char fw_build_id[129];
};

int gta4l_wifi_wlfw_parse_cap(const struct gta4l_wifi_qmi_message *message,
    struct gta4l_wifi_capability *capability);

/* Minimal ordered WLFW handshake tracker. Host-cap is optional: sending
 * WLFW_EV_SKIP_HOST_CAP moves the same path as HOST_CAP_DONE. */
enum gta4l_wifi_wlfw_event {
	GTA4L_WIFI_WLFW_EV_SERVER_ARRIVE = 1,
	GTA4L_WIFI_WLFW_EV_REGISTER_DONE,
	GTA4L_WIFI_WLFW_EV_SKIP_HOST_CAP,
	GTA4L_WIFI_WLFW_EV_HOST_CAP_DONE,
	GTA4L_WIFI_WLFW_EV_MSA_INFO_DONE,
	GTA4L_WIFI_WLFW_EV_MSA_READY_DONE,
	GTA4L_WIFI_WLFW_EV_CAP_DONE,
	GTA4L_WIFI_WLFW_EV_MSA_READY_IND,
	GTA4L_WIFI_WLFW_EV_BDF_DONE,
	GTA4L_WIFI_WLFW_EV_CAL_DONE,
	GTA4L_WIFI_WLFW_EV_FW_READY_IND,
	GTA4L_WIFI_WLFW_EV_WLAN_CFG_DONE,
	GTA4L_WIFI_WLFW_EV_WLAN_MODE_DONE,
	GTA4L_WIFI_WLFW_EV_FAILED
};

enum gta4l_wifi_wlfw_phase {
	GTA4L_WIFI_WLFW_PHASE_IDLE = 0,
	GTA4L_WIFI_WLFW_PHASE_REGISTER,
	GTA4L_WIFI_WLFW_PHASE_HOST_CAP,
	GTA4L_WIFI_WLFW_PHASE_MSA_INFO,
	GTA4L_WIFI_WLFW_PHASE_MSA_READY,
	GTA4L_WIFI_WLFW_PHASE_CAP,
	GTA4L_WIFI_WLFW_PHASE_WAIT_MSA_READY_IND,
	GTA4L_WIFI_WLFW_PHASE_BDF,
	GTA4L_WIFI_WLFW_PHASE_CAL_REPORT,
	GTA4L_WIFI_WLFW_PHASE_WAIT_FW_READY_IND,
	GTA4L_WIFI_WLFW_PHASE_WLAN_CFG,
	GTA4L_WIFI_WLFW_PHASE_WLAN_MODE,
	GTA4L_WIFI_WLFW_PHASE_READY,
	GTA4L_WIFI_WLFW_PHASE_FAILED
};

struct gta4l_wifi_wlfw_state {
	uint8_t phase;
	uint8_t failed;
};

void gta4l_wifi_wlfw_state_init(struct gta4l_wifi_wlfw_state *state);
uint16_t gta4l_wifi_wlfw_next_request(
    const struct gta4l_wifi_wlfw_state *state);
int gta4l_wifi_wlfw_event(struct gta4l_wifi_wlfw_state *state,
    enum gta4l_wifi_wlfw_event event);

/* ---- qsmmu-v500 stage-1 page table builder ---------------------------- */
#define GTA4L_WIFI_SMMU_PTE_VALID (1ull << 0)
#define GTA4L_WIFI_SMMU_PTE_TABLE_OR_PAGE (1ull << 1)
#define GTA4L_WIFI_SMMU_PTE_AF (1ull << 10)
#define GTA4L_WIFI_SMMU_PTE_SH_INNER (3ull << 8)
#define GTA4L_WIFI_SMMU_PTE_NG (1ull << 11)
#define GTA4L_WIFI_SMMU_PTE_AP_UNPRIV (1ull << 6)
#define GTA4L_WIFI_SMMU_PTE_PXN (1ull << 53)
#define GTA4L_WIFI_SMMU_PTE_UXN (1ull << 54)
#define GTA4L_WIFI_SMMU_PTE_ADDR_MASK 0x0000fffffffff000ull
#define GTA4L_WIFI_SMMU_ATTR_INDEX_MASK 0x7ull
#define GTA4L_WIFI_SMMU_DEFAULT_ATTR 0u
#define GTA4L_WIFI_SMMU_TABLE_DESCRIPTOR \
	(GTA4L_WIFI_SMMU_PTE_VALID | GTA4L_WIFI_SMMU_PTE_TABLE_OR_PAGE)

struct gta4l_wifi_smmu_tables {
	uint64_t l1[512];
	uint64_t l2[512];
	uint64_t l3[GTA4L_WIFI_SMMU_L3_PAGES][512];
	uint64_t l1_pa;
	uint64_t l2_pa;
	uint64_t l3_pa[GTA4L_WIFI_SMMU_L3_PAGES];
};

/* Initialize empty tables backed by page-aligned physical addresses. */
int gta4l_wifi_smmu_init(struct gta4l_wifi_smmu_tables *tables,
    uint64_t l1_pa, uint64_t l2_pa,
    const uint64_t l3_pa[GTA4L_WIFI_SMMU_L3_PAGES]);

/* Map contiguous physical pages into the bounded 0xa0000000+8 MiB IOVA
 * window. Only pages inside that window are accepted; attributes are
 * normal memory, inner shareable, AF=1, EL1 RW, execute-never. */
int gta4l_wifi_smmu_map(struct gta4l_wifi_smmu_tables *tables,
    uint32_t iova_base, uint64_t pa_base, uint32_t bytes,
    uint32_t attr_index);

/* Translate one mapped IOVA to its output physical address. */
int gta4l_wifi_smmu_translate(
    const struct gta4l_wifi_smmu_tables *tables, uint32_t iova,
    uint64_t *pa);

/* ---- W1 read-only probe helpers --------------------------------------- */
struct gta4l_wifi_scm_call {
	uint64_t function;
	uint64_t arginfo;
	uint64_t args[4];
};

uint64_t gta4l_wifi_scm_function(uint32_t owner, uint32_t service,
    uint32_t command, int fast);
void gta4l_wifi_scm_is_call_available(uint32_t service, uint32_t command,
    struct gta4l_wifi_scm_call *call);
void gta4l_wifi_scm_pas_supported(uint32_t pas_id,
    struct gta4l_wifi_scm_call *call);
int gta4l_wifi_scm_result_supported(int64_t status, uint64_t result);

struct gta4l_wifi_glink_descriptor {
	uint32_t tx_tail;
	uint32_t tx_head;
	uint32_t rx_tail;
	uint32_t rx_head;
	uint8_t bounded;
};

int gta4l_wifi_glink_descriptor_parse(const uint8_t *data, size_t length,
    uint32_t tx_bytes, uint32_t rx_bytes,
    struct gta4l_wifi_glink_descriptor *descriptor);

int gta4l_wifi_smmu_smr_matches(uint32_t smr, uint16_t sid);

struct gta4l_wifi_smmu_scan {
	uint32_t scr0;
	uint32_t id0;
	uint32_t id1;
	uint32_t id2;
	uint32_t nsmrg;
	uint32_t numcb;
	uint32_t pgshift;
	uint32_t numpage;
	uint32_t gr1_offset;
	uint32_t layout_valid;
	uint32_t valid_smrs;
	uint32_t matching_smrs;
	uint32_t match_index;
	uint32_t match_smr;
	uint32_t match_s2cr;
	uint32_t match_cb;
	uint32_t match_type;
	int32_t free_smr;
	uint32_t free_smr_s2cr;
	int32_t free_cb;
	uint32_t cb_scanned;
	uint32_t cb_used[GTA4L_WIFI_SMMU_MAX_CB / 32u];
	uint32_t cb_busy[GTA4L_WIFI_SMMU_MAX_CB / 32u];
};

/* scan_init parses ID0/ID1 and validates the GR0/GR1/CB layout. scan_smr
 * must be called for ascending indices 0..nsmrg-1 before scan_cb records
 * each context bank; scan_finish derives free_cb from both masks. */
int gta4l_wifi_smmu_scan_init(struct gta4l_wifi_smmu_scan *scan,
    uint32_t scr0, uint32_t id0, uint32_t id1, uint32_t id2);
void gta4l_wifi_smmu_scan_smr(struct gta4l_wifi_smmu_scan *scan,
    uint32_t index, uint32_t smr, uint32_t s2cr);
void gta4l_wifi_smmu_scan_cb(struct gta4l_wifi_smmu_scan *scan,
    uint32_t cb, uint32_t cbar, uint32_t cba2r, uint32_t sctlr);
uint32_t gta4l_wifi_smmu_scan_cb_base(
    const struct gta4l_wifi_smmu_scan *scan, uint32_t cb);
void gta4l_wifi_smmu_scan_finish(struct gta4l_wifi_smmu_scan *scan);

/* ---- firmware SHA-256 and pinned manifest ----------------------------- */
struct gta4l_wifi_sha256_ctx {
	uint32_t state[8];
	uint64_t total;
	uint32_t used;
	uint8_t buffer[64];
};

void gta4l_wifi_sha256_init(struct gta4l_wifi_sha256_ctx *ctx);
void gta4l_wifi_sha256_update(struct gta4l_wifi_sha256_ctx *ctx,
    const uint8_t *data, size_t length);
void gta4l_wifi_sha256_final(struct gta4l_wifi_sha256_ctx *ctx,
    uint8_t digest[32]);
void gta4l_wifi_sha256(const uint8_t *data, size_t length, uint8_t digest[32]);

struct gta4l_wifi_firmware_pin {
	const char *name;
	uint32_t bytes;
	uint8_t sha256[32];
};

/* Known SM-T505N stock NON-HLOS files (case-insensitive names). SM-T500
 * files are not yet pinned; a mismatch fails closed. */
extern const struct gta4l_wifi_firmware_pin gta4l_wifi_firmware_pins[];
extern const size_t gta4l_wifi_firmware_pin_count;

const struct gta4l_wifi_firmware_pin *gta4l_wifi_firmware_pin_find(
    const char *name);
int gta4l_wifi_firmware_verify(const uint8_t *data, size_t length,
    const struct gta4l_wifi_firmware_pin *pin);

/* ---- W2 firmware transport, RPM-GLINK and MPSS boot helpers ----------- */
struct gta4l_wifi_block_io {
	void *context;
	uint64_t bytes;
	/* Byte-offset read into destination; zero on success. */
	int (*read)(void *context, uint64_t offset, void *destination,
	    uint32_t bytes);
};

struct gta4l_wifi_gpt_partition {
	uint64_t first_lba;
	uint64_t last_lba;
	uint32_t sector_size;
	char name[37];
};

int gta4l_wifi_gpt_find(const struct gta4l_wifi_block_io *io,
    const char *name, struct gta4l_wifi_gpt_partition *partition);

struct gta4l_wifi_fat_fs {
	const struct gta4l_wifi_block_io *io;
	uint64_t base_offset;
	uint64_t partition_bytes;
	uint32_t bytes_per_sector;
	uint32_t sectors_per_cluster;
	uint32_t cluster_bytes;
	uint32_t reserved_sectors;
	uint32_t num_fats;
	uint32_t fat_sectors;
	uint32_t root_entries;
	uint32_t root_cluster;
	uint32_t total_sectors;
	uint32_t root_dir_sectors;
	uint32_t data_start_sector;
	uint32_t max_cluster;
	uint32_t cluster_count;
	uint8_t fat32;
	uint8_t cache_valid;
	uint64_t cache_offset;
	uint8_t cache[GTA4L_WIFI_FAT_CACHE_BYTES];
};

struct gta4l_wifi_fat_file {
	uint32_t first_cluster;
	uint32_t bytes;
	uint8_t attr;
};

int gta4l_wifi_fat_mount(const struct gta4l_wifi_block_io *io,
    uint64_t partition_offset, uint64_t partition_bytes,
    struct gta4l_wifi_fat_fs *fs);
int gta4l_wifi_fat_find(struct gta4l_wifi_fat_fs *fs,
    const char *path, struct gta4l_wifi_fat_file *file);
/* Read a pinned file, streaming into destination when non-NULL, and verify
 * its exact size and SHA-256 before returning GTA4L_WIFI_OK. */
int gta4l_wifi_fat_read_pinned(struct gta4l_wifi_fat_fs *fs,
    const char *path, uint8_t *destination, uint32_t capacity,
    const struct gta4l_wifi_firmware_pin *pin, uint32_t *bytes_out);

extern const struct gta4l_wifi_firmware_pin gta4l_wifi_modem_pins[];
extern const size_t gta4l_wifi_modem_pin_count;
const struct gta4l_wifi_firmware_pin *gta4l_wifi_modem_pin_find(
    const char *name);

struct gta4l_wifi_mdt_segment {
	uint32_t index;
	uint32_t paddr;
	uint32_t filesz;
	uint32_t memsz;
	uint32_t flags;
};

struct gta4l_wifi_mdt_image {
	uint32_t segment_count;
	uint32_t min_paddr;
	uint32_t max_paddr;
	uint32_t span;
	uint32_t metadata_bytes;
	uint32_t hash_segment;
	uint16_t phdr_count;
	uint8_t relocatable;
	struct gta4l_wifi_mdt_segment segments[GTA4L_WIFI_MDT_MAX_SEGMENTS];
};

int gta4l_wifi_mdt_parse(const uint8_t *data, size_t length,
    struct gta4l_wifi_mdt_image *image);
int gta4l_wifi_mdt_segment_place(const struct gta4l_wifi_mdt_image *image,
    uint32_t index, uint64_t mem_phys, uint64_t mem_size,
    uint64_t *offset);

struct gta4l_wifi_rpm_toc {
	uint32_t tx_offset;
	uint32_t tx_length;
	uint32_t rx_offset;
	uint32_t rx_length;
};

int gta4l_wifi_rpm_toc_parse(const uint8_t toc[GTA4L_WIFI_RPM_TOC_SIZE],
    struct gta4l_wifi_rpm_toc *out);

struct gta4l_wifi_rpm_io {
	void *context;
	uint32_t (*read32)(void *context, uint32_t offset);
	void (*write32)(void *context, uint32_t offset, uint32_t value);
	void (*kick)(void *context);
};

struct gta4l_wifi_rpm_glink {
	const struct gta4l_wifi_rpm_io *io;
	struct gta4l_wifi_rpm_toc toc;
	void (*data_cb)(void *data_context, const uint8_t *data,
	    size_t length);
	void *data_context;
	uint32_t features;
	uint16_t lcid;
	uint16_t rcid;
	uint8_t version_sent;
	uint8_t version_acked;
	uint8_t remote_version_seen;
	uint8_t open_sent;
	uint8_t open_ack_received;
	uint8_t remote_open_received;
	uint8_t channel_up;
	uint8_t channel_closed;
	uint8_t rx_active;
	uint8_t rx_error;
	uint8_t tx_error;
	uint32_t rx_total;
	uint32_t rx_received;
	uint32_t rx_commands;
	uint32_t rx_packets;
	uint32_t tx_packets;
	uint32_t kick_count;
	uint32_t error_count;
	uint8_t rx_packet[GTA4L_WIFI_RPM_GLINK_RX_MAX];
};

int gta4l_wifi_rpm_glink_init(struct gta4l_wifi_rpm_glink *glink,
    const struct gta4l_wifi_rpm_io *io,
    const struct gta4l_wifi_rpm_toc *toc);
int gta4l_wifi_rpm_glink_start(struct gta4l_wifi_rpm_glink *glink);
int gta4l_wifi_rpm_glink_open(struct gta4l_wifi_rpm_glink *glink,
    uint16_t lcid, const char *name);
int gta4l_wifi_rpm_glink_poll(struct gta4l_wifi_rpm_glink *glink);
int gta4l_wifi_rpm_glink_send(struct gta4l_wifi_rpm_glink *glink,
    const uint8_t *data, size_t length);

struct gta4l_wifi_rpm_response {
	uint32_t header_length;
	uint32_t messages;
	uint32_t success;
	uint32_t absent;
	uint32_t remote_errors;
	uint32_t unknown;
};

int gta4l_wifi_rpm_parse_response(const uint8_t *data, size_t length,
    struct gta4l_wifi_rpm_response *response);

void gta4l_wifi_scm_pas_init_image(uint32_t pas_id, uint64_t metadata_pa,
    struct gta4l_wifi_scm_call *call);
void gta4l_wifi_scm_pas_mem_setup(uint32_t pas_id, uint64_t addr,
    uint64_t size, struct gta4l_wifi_scm_call *call);
void gta4l_wifi_scm_pas_auth_and_reset(uint32_t pas_id,
    struct gta4l_wifi_scm_call *call);
int gta4l_wifi_scm_call_ok(int64_t status, uint64_t result);

struct gta4l_wifi_smem_write_io {
	void *context;
	int (*write)(void *context, uint32_t offset, const void *source,
	    uint32_t bytes);
};

int gta4l_wifi_smem_alloc_uncached(
    const struct gta4l_wifi_smem_reader *reader,
    const struct gta4l_wifi_smem_write_io *writer,
    const struct gta4l_wifi_smem_layout *layout, uint16_t host0,
    uint16_t host1, uint16_t item, const uint8_t *payload, uint32_t bytes,
    struct gta4l_wifi_smem_item *allocated);

size_t gta4l_wifi_smp2p_build_outbound(uint8_t *out, size_t capacity,
    uint16_t local_pid, uint16_t remote_pid, const char *entry,
    uint8_t version, uint32_t features);

/* ---- W3 GLINK native transport, rmtfs and SCM assign helpers ---------- */
size_t gta4l_wifi_wlfw_cal_report(uint8_t *out, size_t capacity,
    uint16_t transaction);

struct gta4l_wifi_wlfw_msa_region {
	uint64_t address;
	uint32_t size;
	uint8_t secure;
};

int gta4l_wifi_wlfw_parse_msa_info(
    const struct gta4l_wifi_qmi_message *message, uint64_t base,
    uint32_t size, struct gta4l_wifi_wlfw_msa_region *regions,
    size_t capacity, size_t *count);

struct gta4l_wifi_scm_vmperm {
	uint32_t vmid;
	uint32_t perm;
};

int gta4l_wifi_scm_assign_mem(uint8_t *metadata, uint64_t metadata_pa,
    uint64_t address, uint64_t size, const uint32_t *from_vmids,
    size_t from_count, const struct gta4l_wifi_scm_vmperm *to,
    size_t to_count, struct gta4l_wifi_scm_call *call);

struct gta4l_wifi_glink_io {
	void *context;
	uint32_t (*read32)(void *context, uint32_t offset);
	void (*write32)(void *context, uint32_t offset, uint32_t value);
	void (*barrier)(void *context);
	void (*kick)(void *context);
};

struct gta4l_wifi_glink_local_intent {
	uint8_t *data;
	uint32_t size;
	uint32_t id;
	uint32_t fill;
};

struct gta4l_wifi_glink_remote_intent {
	uint32_t id;
	uint32_t size;
	uint8_t busy;
	uint8_t valid;
};

#define GTA4L_WIFI_GLINK_PENDING_BYTES 32u
#define GTA4L_WIFI_GLINK_MAX_PENDING 8u
struct gta4l_wifi_glink_pending {
	uint8_t frame[GTA4L_WIFI_GLINK_PENDING_BYTES];
	uint32_t length;
};

struct gta4l_wifi_glink {
	const struct gta4l_wifi_glink_io *io;
	uint32_t desc_offset;
	uint32_t tx_offset;
	uint32_t tx_bytes;
	uint32_t rx_offset;
	uint32_t rx_bytes;
	uint16_t lcid;
	uint16_t rcid;
	uint32_t features;
	uint32_t next_local_id;
	struct gta4l_wifi_glink_local_intent
	    local[GTA4L_WIFI_GLINK_MAX_LOCAL_INTENTS];
	size_t local_count;
	struct gta4l_wifi_glink_remote_intent
	    remote[GTA4L_WIFI_GLINK_MAX_REMOTE_INTENTS];
	struct gta4l_wifi_glink_pending
	    pending[GTA4L_WIFI_GLINK_MAX_PENDING];
	size_t pending_count;
	void (*data_cb)(void *context, const uint8_t *data, size_t length);
	void *data_context;
	uint32_t rx_messages;
	uint32_t tx_messages;
	uint32_t rx_data_bytes;
	uint32_t rx_errors;
	uint32_t tx_kicks;
	uint32_t last_command;
	uint8_t version_sent;
	uint8_t remote_version_seen;
	uint8_t version_acked;
	uint8_t remote_open_seen;
	uint8_t local_open_sent;
	uint8_t open_ack_received;
	uint8_t reserved;
	uint8_t channel_up;
	uint8_t failed;
};

int gta4l_wifi_glink_init(struct gta4l_wifi_glink *glink,
    const struct gta4l_wifi_glink_io *io, uint32_t desc_offset,
    uint32_t tx_offset, uint32_t tx_bytes, uint32_t rx_offset,
    uint32_t rx_bytes);
int gta4l_wifi_glink_config_intents(struct gta4l_wifi_glink *glink,
    uint8_t *const *buffers, const uint32_t *sizes, size_t count);
int gta4l_wifi_glink_start(struct gta4l_wifi_glink *glink);
int gta4l_wifi_glink_send(struct gta4l_wifi_glink *glink,
    const uint8_t *data, size_t length);
int gta4l_wifi_glink_request_intent(struct gta4l_wifi_glink *glink,
    uint32_t size);
int gta4l_wifi_glink_poll(struct gta4l_wifi_glink *glink);

struct gta4l_wifi_rmtfs_file {
	char path[24];
	uint8_t *data;
	uint32_t bytes;
};

struct gta4l_wifi_rmtfs {
	struct gta4l_wifi_rmtfs_file files[GTA4L_WIFI_RMTFS_MAX_FILES];
	size_t file_count;
	uint8_t *shared;
	uint64_t shared_pa;
	uint32_t shared_size;
	uint32_t opened[GTA4L_WIFI_RMTFS_MAX_FILES];
	uint32_t requests;
	uint32_t errors;
	uint32_t sectors_read;
	uint32_t sectors_written;
	uint16_t last_message_id;
	uint16_t last_result;
	uint16_t last_error;
	uint32_t last_caller;
	uint8_t last_direction;
	uint8_t last_entries;
	uint32_t last_first_sector;
	uint32_t last_first_count;
	uint32_t last_first_phys;
};

void gta4l_wifi_rmtfs_init(struct gta4l_wifi_rmtfs *rmtfs,
    uint8_t *shared, uint64_t shared_pa, uint32_t shared_size);
int gta4l_wifi_rmtfs_add_file(struct gta4l_wifi_rmtfs *rmtfs,
    const char *path, uint8_t *data, uint32_t bytes);
int gta4l_wifi_rmtfs_handle(struct gta4l_wifi_rmtfs *rmtfs,
    const uint8_t *request, size_t length, uint8_t *response,
    size_t capacity, size_t *response_length);

/* ---- W4 stage-1 SMMU programming, CE/HTC/WMI-TLV/HTT/scan ------------ */
#define GTA4L_WIFI_SMMU_REG_GFSYNR0 0x0050u
#define GTA4L_WIFI_SMMU_GFSR_USF (1u << 1)
#define GTA4L_WIFI_SMMU_REG_GR0_TLBGSYNC 0x0070u
#define GTA4L_WIFI_SMMU_REG_GR0_TLBGSTATUS 0x0074u
#define GTA4L_WIFI_SMMU_CB_S1_TLBIASID 0x0610u
#define GTA4L_WIFI_SMMU_CB_TLBSYNC 0x07f0u
#define GTA4L_WIFI_SMMU_CB_TLBSTATUS 0x07f4u
#define GTA4L_WIFI_SMMU_CBAR_S1 0x0001f300u
#define GTA4L_WIFI_SMMU_CBA2R_VA64 0x00000001u
#define GTA4L_WIFI_SMMU_TCR_S1 0x0080351cu
#define GTA4L_WIFI_SMMU_TCR2_S1 0x00038011u
#define GTA4L_WIFI_SMMU_MAIR0_S1 0xf404ff44u
#define GTA4L_WIFI_SMMU_MAIR1_S1 0x00000000u
#define GTA4L_WIFI_SMMU_SCTLR_S1 0x00000067u
#define GTA4L_WIFI_SMMU_SMR_WLAN \
	(GTA4L_WIFI_SMMU_SMR_VALID | \
	((uint32_t)GTA4L_WIFI_SMMU_SID_MASK << GTA4L_WIFI_SMMU_SMR_MASK_SHIFT) | \
	(uint32_t)GTA4L_WIFI_SMMU_SID)

struct gta4l_wifi_smmu_config {
	uint32_t cbar;
	uint32_t cba2r;
	uint32_t tcr;
	uint32_t tcr2;
	uint32_t mair0;
	uint32_t mair1;
	uint32_t sctlr;
	uint32_t smr;
	uint32_t s2cr;
	uint64_t ttbr0;
};

int gta4l_wifi_smmu_config_build(struct gta4l_wifi_smmu_config *config,
    uint32_t smr_index, uint32_t cb, uint64_t l1_pa);

/* WCN3990 copy-engine layout (ath10k ce.c/snoc.c/hw.c values). */
#define GTA4L_WIFI_CE_REG_SRC_BASE_LOW 0x0000u
#define GTA4L_WIFI_CE_REG_SRC_BASE_HIGH 0x0004u
#define GTA4L_WIFI_CE_REG_SRC_SIZE 0x0008u
#define GTA4L_WIFI_CE_REG_DST_BASE_LOW 0x000cu
#define GTA4L_WIFI_CE_REG_DST_BASE_HIGH 0x0010u
#define GTA4L_WIFI_CE_REG_DST_SIZE 0x0014u
#define GTA4L_WIFI_CE_REG_CTRL1 0x0018u
#define GTA4L_WIFI_CE_REG_HOST_IE 0x002cu
#define GTA4L_WIFI_CE_REG_STATUS 0x0030u
#define GTA4L_WIFI_CE_REG_MISC_IE 0x0034u
#define GTA4L_WIFI_CE_REG_SRC_WRITE 0x003cu
#define GTA4L_WIFI_CE_REG_DST_WRITE 0x0040u
#define GTA4L_WIFI_CE_REG_SRC_READ 0x0044u
#define GTA4L_WIFI_CE_REG_DST_READ 0x0048u
#define GTA4L_WIFI_CE_REG_SRC_WM 0x004cu
#define GTA4L_WIFI_CE_REG_DST_WM 0x0050u
#define GTA4L_WIFI_CE_WRAPPER_RRI_LOW 0x0004u
#define GTA4L_WIFI_CE_WRAPPER_RRI_HIGH 0x0008u
#define GTA4L_WIFI_CE_ATTR_DIS_INTR 8u
#define GTA4L_WIFI_CE_DESC_BYTES 16u
#define GTA4L_WIFI_CE_DESC_FLAG_GATHER 1u
#define GTA4L_WIFI_CE_DESC_HIGH_GATHER (1u << 31)
#define GTA4L_WIFI_CE_CTRL1_RESET 0x00080000u
#define GTA4L_WIFI_CE_CTRL1_SRC_RING (1u << 17)
#define GTA4L_WIFI_CE_CTRL1_DST_RING (1u << 18)
#define GTA4L_WIFI_CE_SHADOW_SEND_0 0x0000u
#define GTA4L_WIFI_CE_SHADOW_SEND_3 0x000cu
#define GTA4L_WIFI_CE_SHADOW_SEND_4 0x0010u
#define GTA4L_WIFI_CE_SHADOW_SEND_5 0x0014u
#define GTA4L_WIFI_CE_SHADOW_SEND_7 0x001cu

struct gta4l_wifi_ce_host_cfg {
	uint32_t flags;
	uint32_t src_n;
	uint32_t src_max;
	uint32_t dst_n;
	uint32_t callback;
};

extern const struct gta4l_wifi_ce_host_cfg gta4l_wifi_ce_host_cfg[];
extern const size_t gta4l_wifi_ce_host_cfg_count;

void gta4l_wifi_ce_desc_build(uint8_t desc[GTA4L_WIFI_CE_DESC_BYTES],
    uint32_t iova, uint16_t bytes, uint16_t flags, int gather);
int gta4l_wifi_htc_service_map(uint16_t service, uint8_t *uplink,
    uint8_t *downlink);

/* HTC endpoints and 8-byte message header. */
#define GTA4L_WIFI_HTC_MAX_ENDPOINTS 9u
#define GTA4L_WIFI_HTC_HEADER_BYTES 8u
#define GTA4L_WIFI_HTC_MAX_TX_BYTES 2048u
#define GTA4L_WIFI_HTC_MAX_RX_BYTES 4096u
#define GTA4L_WIFI_HTC_FLAG_NEED_CREDIT_UPDATE 1u
#define GTA4L_WIFI_HTC_FLAG_TRAILER 2u
#define GTA4L_WIFI_HTC_MSG_READY 1u
#define GTA4L_WIFI_HTC_MSG_CONNECT_SERVICE 2u
#define GTA4L_WIFI_HTC_MSG_CONNECT_SERVICE_RESP 3u
#define GTA4L_WIFI_HTC_MSG_SETUP_COMPLETE_EX 5u
#define GTA4L_WIFI_HTC_SERVICE_CONTROL 0x0001u
#define GTA4L_WIFI_HTC_SERVICE_WMI 0x0100u
#define GTA4L_WIFI_HTC_SERVICE_HTT 0x0300u
#define GTA4L_WIFI_HTC_SERVICE_LOG 0x0600u

struct gta4l_wifi_htc_ready {
	uint16_t credit_count;
	uint16_t credit_size;
	uint16_t alt_credit_size;
	uint8_t max_endpoints;
	uint8_t version;
	uint8_t bundle;
	uint8_t extended;
};

struct gta4l_wifi_htc_connect {
	uint8_t status;
	uint8_t endpoint;
	uint16_t max_len;
};

struct gta4l_wifi_htc_rx_info {
	uint8_t endpoint;
	uint8_t flags;
	uint16_t length;
	uint16_t trailer;
	const uint8_t *payload;
	uint32_t payload_length;
};

int gta4l_wifi_htc_parse_ready(const uint8_t *data, size_t length,
    struct gta4l_wifi_htc_ready *ready);
int gta4l_wifi_htc_parse_connect(const uint8_t *data, size_t length,
    uint16_t service, struct gta4l_wifi_htc_connect *connect);
size_t gta4l_wifi_htc_build_connect(uint8_t *out, size_t capacity,
    uint16_t service, uint16_t total_credits);
size_t gta4l_wifi_htc_build_setup_complete(uint8_t *out, size_t capacity);
size_t gta4l_wifi_htc_build_send(uint8_t *out, size_t capacity,
    uint8_t endpoint, uint8_t flags, uint8_t sequence,
    const uint8_t *payload, uint32_t bytes);
int gta4l_wifi_htc_parse_rx(const uint8_t *data, size_t length,
    uint32_t endpoint_count, int32_t *credits,
    struct gta4l_wifi_htc_rx_info *info);

/* WMI-TLV commands, events and HTT rings. */
#define GTA4L_WIFI_WMI_MAX_CHUNKS 16u
#define GTA4L_WIFI_WMI_MAX_MEM_REQUESTS 16u
#define GTA4L_WIFI_WMI_CHANNELS 38u
#define GTA4L_WIFI_WMI_CMD_PDEV_SET_PARAM 0x4003u
#define GTA4L_WIFI_WMI_CMD_PDEV_SET_REGDOMAIN 0x4001u
#define GTA4L_WIFI_WMI_CMD_SCAN_CHAN_LIST 0x3003u
#define GTA4L_WIFI_WMI_CMD_VDEV_CREATE 0x5001u
#define GTA4L_WIFI_WMI_CMD_START_SCAN 0x3001u
#define GTA4L_WIFI_WMI_CMD_INIT 0x0001u
#define GTA4L_WIFI_WMI_EVENT_SERVICE_READY 1u
#define GTA4L_WIFI_WMI_EVENT_READY 2u
#define GTA4L_WIFI_WMI_EVENT_SERVICE_AVAILABLE 3u
#define GTA4L_WIFI_WMI_EVENT_SCAN 0x3001u
#define GTA4L_WIFI_WMI_EVENT_CHAN_INFO 0x4002u
#define GTA4L_WIFI_WMI_EVENT_MGMT_RX 0x7001u
#define GTA4L_WIFI_WMI_TLV_SERVICE_READY 32u
#define GTA4L_WIFI_WMI_TLV_REG_CAPS 33u
#define GTA4L_WIFI_WMI_TLV_MEM_REQ 34u
#define GTA4L_WIFI_WMI_TLV_READY 35u
#define GTA4L_WIFI_WMI_TLV_INIT_CMD 74u
#define GTA4L_WIFI_WMI_TLV_RESOURCE_CFG 75u
#define GTA4L_WIFI_WMI_TLV_MEM_CHUNK 76u
#define GTA4L_WIFI_WMI_ABI_VER0 0x01000000u
#define GTA4L_WIFI_WMI_ABI_VER1 53u
#define GTA4L_WIFI_WMI_ABI_NS0 0x5f414351u
#define GTA4L_WIFI_WMI_ABI_NS1 0x00004c4du

struct gta4l_wifi_wmi_mem_request {
	uint32_t id;
	uint32_t unit_size;
	uint32_t flags;
	uint32_t units;
};

struct gta4l_wifi_wmi_service_ready {
	uint8_t abi_valid;
	uint8_t rx_full_reorder;
	uint8_t ack_rssi;
	uint8_t extend_address;
	uint32_t fw_build;
	uint32_t abi_version;
	uint32_t abi_minor;
	uint32_t service_words;
	uint32_t num_mem_requests;
	uint32_t regdomain;
	uint32_t reg_2g_low;
	uint32_t reg_2g_high;
	uint32_t reg_5g_low;
	uint32_t reg_5g_high;
	uint32_t scan_channels;
	uint32_t board_id;
	struct gta4l_wifi_wmi_mem_request
	    requests[GTA4L_WIFI_WMI_MAX_MEM_REQUESTS];
};

struct gta4l_wifi_wmi_mem_chunk {
	uint32_t id;
	uint32_t iova;
	uint32_t bytes;
	uint32_t upper;
};

const uint8_t *gta4l_wifi_wmi_tlv(const uint8_t *data, uint32_t length,
    uint16_t tag, unsigned int nth, uint16_t *out_length);
int gta4l_wifi_wmi_event_id(const uint8_t *data, size_t length,
    uint32_t *id, const uint8_t **payload, uint32_t *payload_length);
int gta4l_wifi_wmi_parse_service_ready(const uint8_t *data, size_t length,
    struct gta4l_wifi_wmi_service_ready *ready);
int gta4l_wifi_wmi_parse_service_available(const uint8_t *data,
    size_t length, int *ack_rssi, int *extend_address);
size_t gta4l_wifi_wmi_build_init(uint8_t *out, size_t capacity,
    const struct gta4l_wifi_wmi_mem_chunk *chunks, size_t chunk_count,
    int rx_full_reorder, int ack_rssi, int extend_address);
size_t gta4l_wifi_wmi_build_pdev_param(uint8_t *out, size_t capacity,
    uint32_t param_id, uint32_t value);
size_t gta4l_wifi_wmi_build_regdomain(uint8_t *out, size_t capacity);
size_t gta4l_wifi_wmi_build_scan_channel_list(uint8_t *out,
    size_t capacity);
size_t gta4l_wifi_wmi_build_vdev_create(uint8_t *out, size_t capacity,
    const uint8_t mac[6]);
size_t gta4l_wifi_wmi_build_start_scan(uint8_t *out, size_t capacity,
    uint32_t scan_id);

struct gta4l_wifi_wmi_ready_event {
	uint32_t sw_version;
	uint32_t abi_version;
	uint32_t status;
};

struct gta4l_wifi_wmi_scan_event {
	uint32_t type;
	uint32_t reason;
	uint32_t mhz;
};

struct gta4l_wifi_wmi_chan_info {
	int32_t noise;
	uint32_t clear;
	uint32_t cycles;
};

struct gta4l_wifi_wmi_mgmt_rx {
	uint32_t channel;
	uint32_t snr;
	uint32_t frame_length;
	uint32_t status;
	uint32_t frame_bytes;
	const uint8_t *frame;
	const uint8_t *bssid;
	uint8_t frame_type;
	uint16_t beacon_interval;
	uint16_t capability;
};

int gta4l_wifi_wmi_parse_ready(const uint8_t *data, size_t length,
    struct gta4l_wifi_wmi_ready_event *ready);
int gta4l_wifi_wmi_parse_scan_event(const uint8_t *data, size_t length,
    struct gta4l_wifi_wmi_scan_event *event);
int gta4l_wifi_wmi_parse_chan_info(const uint8_t *data, size_t length,
    struct gta4l_wifi_wmi_chan_info *info);
int gta4l_wifi_wmi_parse_mgmt_rx(const uint8_t *data, size_t length,
    struct gta4l_wifi_wmi_mgmt_rx *info);

#define GTA4L_WIFI_HTT_RX_RING_ENTRIES 2048u
#define GTA4L_WIFI_HTT_RX_RING_FILL 1023u
#define GTA4L_WIFI_HTT_RX_BUFFER_BYTES 2048u
#define GTA4L_WIFI_HTT_FRAG_DESCRIPTORS 1056u
#define GTA4L_WIFI_HTT_FRAG_DESC_BYTES 72u
#define GTA4L_WIFI_HTT_MSG_VERSION 0u
size_t gta4l_wifi_htt_build_version(uint8_t *out, size_t capacity);
size_t gta4l_wifi_htt_build_frag_bank(uint8_t *out, size_t capacity,
    uint32_t frag_iova);
size_t gta4l_wifi_htt_build_rx_ring(uint8_t *out, size_t capacity,
    uint32_t index_iova, uint32_t ring_iova);
size_t gta4l_wifi_htt_build_aggr(uint8_t *out, size_t capacity);
int gta4l_wifi_htt_rx_ring_fill(uint8_t *ring, uint8_t *index,
    uint32_t ring_entries, uint32_t fill, uint32_t buffer_iova,
    uint32_t buffer_bytes);
int gta4l_wifi_htt_parse_version(const uint8_t *data, size_t length,
    uint8_t *major, uint8_t *minor);


#ifdef __cplusplus
}
#endif

#endif /* GTA4L_WIFI_CORE_H */
