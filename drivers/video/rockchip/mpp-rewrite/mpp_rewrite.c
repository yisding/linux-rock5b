// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal Rockchip MPP service compatibility rewrite.
 *
 * This is an ABI-first char device for /dev/mpp_service.  It deliberately
 * keeps the BSP userspace ABI while rebuilding the RK3588 execution paths on
 * top of public DMA/IOMMU APIs.
 *
 * Provenance: an independent implementation written against the Rockchip BSP
 * driver as a behavioural reference. No BSP source is compiled, adapted, or
 * copied here; register offsets, bit positions and table contents are
 * functional facts about the silicon, and the comments that depend on a BSP
 * contract name the file and function they were derived from. This is not a
 * Chinese-wall reimplementation and does not claim to be.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/atomic.h>
#include <linux/bitmap.h>
#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/debugfs.h>
#include <linux/device.h>
#include <linux/delay.h>
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/iommu.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kfifo.h>
#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/math.h>
#include <linux/math64.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/proc_fs.h>
#include <linux/property.h>
#include <linux/refcount.h>
#include <linux/reset.h>
#include <linux/scatterlist.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <soc/rockchip/rockchip_iommu.h>
#include <soc/rockchip/vsi_iommu.h>
#include <uapi/linux/rk-mpp.h>

static_assert(sizeof(struct mpp_request) == 24);
static_assert(offsetof(struct mpp_request, data_ptr) == 16);

/* Kernel-private decoded request; the installed UAPI keeps a fixed u64. */
struct rk_mpp_request {
	u32 cmd;
	u32 flags;
	u32 size;
	u32 offset;
	void __user *data;
};

#define mpp_request rk_mpp_request

#if IS_ENABLED(CONFIG_ROCKCHIP_MPP_REWRITE_KUNIT_TEST)
#include <linux/fdtable.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <kunit/test.h>
#endif

#define RK_MPP_REWRITE_VERSION		"rk3588-mpp-rewrite-0.2"
#define RK_MPP_MAX_MSG_NUM		16
#define RK_MPP_MAX_BATCH_WAIT_MSGS	64
#define RK_MPP_MAX_BATCH_MSGS		RK_MPP_MAX_BATCH_WAIT_MSGS
#define RK_MPP_MAX_BATCH_REQS		RK_MPP_MAX_BATCH_WAIT_MSGS
#define RK_MPP_MAX_REG_TRANS_NUM	80
#define RK_MPP_MAX_HW_REGS		4
#define RK_MPP_MAX_REGIONS		RK_MPP_MAX_HW_REGS
#define RK_MPP_MAX_AUX_IRQS		3
#define RK_MPP_MAX_REG_REQS		(RK_MPP_MAX_MSG_NUM * \
					 RK_MPP_MAX_REGIONS)
#define RK_MPP_MAX_JOB_PAYLOAD		(128 * 1024)
#define RK_MPP_MAX_REG_IMAGE_BYTES	RK_MPP_MAX_JOB_PAYLOAD
#define RK_MPP_MAX_RCB_ELEMS		16
#define RK_MPP_RKVENC_MAX_RCB_ELEMS	4
#define RK_MPP_RKVENC_MAX_SLICE_FIFO	256
#define RK_MPP_RKVENC_MAX_DCHS_CORES	4
#define RK_MPP_RKVENC_MAX_DCHS_ID	4
#define RK_MPP_CORE_COUNTER_COUNT	4
#define RK_MPP_RKVDEC_MAX_CCU_CORES	4
#define RK_MPP_CLUSTER_MAX_DMA_GROUPS	(RK_MPP_RKVDEC_MAX_CCU_CORES + 1)
#define RK_MPP_MAX_RESET_DOMAINS	4
#define RK_MPP_MAX_CLUSTERS		4
#define RK_MPP_RKVDEC_PERF_SEL_NUM	64
#define RK_MPP_RKVDEC_LINK_REGION	1
#define RK_MPP_RKVDEC_LINK_NODE_ALIGN	256
#define RK_MPP_RKVDEC_LINK_WRITE_PARTS	6
#define RK_MPP_RKVDEC_LINK_READ_PARTS	2
#define RK_MPP_RKVDEC_LINK_ADD_CFG_NUM	1
#define RK_MPP_DEBUG_EVENT_COUNT	64
#define RK_MPP_RKVDEC_LINK_IRQ_RAW	BIT(9)
#define RK_MPP_RKVDEC_LINK_IRQ_CLEAR_MASK	GENMASK(11, 8)
#define RK_MPP_RKVDEC_LINK_CFG_ADDR_BASE	0x0004
#define RK_MPP_RKVDEC_LINK_CORE_WORK_MODE	BIT(16)
#define RK_MPP_RKVDEC_LINK_CCU_WORK_MODE	BIT(17)
#define RK_MPP_RKVDEC_LINK_FIX_RCB	BIT(20)
#define RK_MPP_RKVDEC_CCU_MODE_SOFT	1
#define RK_MPP_RKVDEC_CCU_MODE_HARD	2
#define RK_MPP_WORK_TIMEOUT_MS		500
/*
 * Bound on how long a session close or reset lets an in-flight frame retire
 * before it resets the core.  It exceeds the watchdog window, so a wedged
 * frame is recovered and accounted by the watchdog, not by this wait.
 */
#define RK_MPP_ABORT_FRAME_WAIT_MS	(2 * RK_MPP_WORK_TIMEOUT_MS)
#define RK_MPP_CCU_STOP_TIMEOUT_US	1000
#define RK_MPP_RKVENC2_MIN_REG_SIZE	0x6000
#define RK_MPP_RKVDEC2_MIN_REG_SIZE	0x05a0
#define RK_MPP_RKVDEC2_CCU_MIN_REG_SIZE	0x0100
#define RK_MPP_AV1_VCD_ABI_OFFSET	0x00000
#define RK_MPP_AV1_CACHE_ABI_OFFSET	0x10000
#define RK_MPP_AV1_AFBC_ABI_OFFSET	0x20000
#define RK_MPP_AV1_AFBC_REGION		2
#define RK_MPP_AV1_VCD_MIN_REG_SIZE	0x0800
#define RK_MPP_AV1_CACHE_MIN_REG_SIZE	0x0298
#define RK_MPP_AV1_AFBC_MIN_REG_SIZE	0x0350
#define RK_MPP_AV1_IRQ_BASE		0x0004
#define RK_MPP_AV1_ERR_MASK		0x0007e000
#define RK_MPP_AV1_PP_CONFIG_WORD	321
#define RK_MPP_AV1_PP_TILE_MASK		GENMASK(10, 9)
#define RK_MPP_AV1_PP_TILE_16X16	BIT(10)
#define RK_MPP_AV1_DIMENSIONS_WORD	4
#define RK_MPP_AV1_BIT_DEPTH_WORD	8
#define RK_MPP_AV1_PADDING_WORD		503
#define RK_MPP_AV1_AFBC_OUTPUT_WORD	505
#define RK_MPP_AV1_CACHE_STATUS0	0x0020
#define RK_MPP_AV1_CACHE_STATUS1	0x0204
#define RK_MPP_AV1_CACHE_MULTI_ID	0x0208
#define RK_MPP_AV1_AFBC_CONTROL		0x0020
#define RK_MPP_AV1_AFBC_INT_ENABLE	0x0034
#define RK_MPP_AV1_AFBC_ACKNOWLEDGE	0x0038
#define RK_MPP_AV1_AFBC_HEADER_BASE	0x0080
#define RK_MPP_AV1_AFBC_FORMAT		0x0100
#define RK_MPP_AV1_AFBC_PAYLOAD_BASE	0x00c0
#define RK_MPP_AV1_AFBC_INPUT_SIZE	0x0140
#define RK_MPP_AV1_AFBC_INPUT_BASE	0x0180
#define RK_MPP_AV1_AFBC_INPUT_STRIDE	0x0200
#define RK_MPP_AV1_AFBC_COMPRESS_ENABLE	0x0340
#define RK_MPP_AV1_AFBC_STREAMS		1
#define RK_MPP_AV1_AFBC_CONTROL_STREAMS	(RK_MPP_AV1_AFBC_STREAMS << 9)
#define RK_MPP_AV1_AFBC_CONTROL_UPDATE	BIT(7)
#define RK_MPP_AV1_AFBC_BLOCK_PIXELS	256
#define RK_MPP_AV1_AFBC_HEADER_ALIGN	64
#define RK_MPP_AV1_AFBC_PAYLOAD_ALIGN	128
#define RK_MPP_AV1_AFBC_8BIT_BPP	12
#define RK_MPP_AV1_AFBC_10BIT_BPP	15
#define RK_MPP_RKVENC2_HW_ID		0x50603312
#define RK_MPP_RKVDEC2_HW_ID		0x53813f05
#define RK_MPP_AV1_HW_ID		0x80019000
#define RK_MPP_TRANSPORT_FLAGS		(MPP_FLAGS_MULTI_MSG | \
					 MPP_FLAGS_LAST_MSG)
#define RK_MPP_JOB_FLAGS		(MPP_FLAGS_REG_FD_NO_TRANS | \
					 MPP_FLAGS_SCL_FD_NO_TRANS | \
					 MPP_FLAGS_REG_OFFSET_ALONE)
#define RK_MPP_KNOWN_FLAGS		(RK_MPP_TRANSPORT_FLAGS | \
					 RK_MPP_JOB_FLAGS | \
					 MPP_FLAGS_POLL_NON_BLOCK | \
					 MPP_FLAGS_SECURE_MODE)
#define RK_MPP_CODEC_INFO_MAX		11
#define RK_MPP_ENC_INFO_BUTT		RK_MPP_CODEC_INFO_MAX
#define RK_MPP_DEC_INFO_WIDTH		1
#define RK_MPP_DEC_INFO_HEIGHT		2
#define RK_MPP_DEC_INFO_BITDEPTH	4
#define RK_MPP_DEC_INFO_BUTT		6
#define RK_MPP_CODEC_INFO_FLAG_NULL	0
#define RK_MPP_CODEC_INFO_FLAG_BUTT	3

enum rk_mpp_device_type {
	RK_MPP_DEVICE_AV1DEC	= 4,
	RK_MPP_DEVICE_RKVDEC	= 9,
	RK_MPP_DEVICE_RKVENC	= 16,
	RK_MPP_DEVICE_BUTT	= 30,
};

enum rk_mpp_reset_domain_state {
	RK_MPP_RESET_DOMAIN_IDLE,
	RK_MPP_RESET_DOMAIN_POWER_DEASSERT,
	RK_MPP_RESET_DOMAIN_RESETTING,
	RK_MPP_RESET_DOMAIN_FAILED,
};

enum rk_mpp_reset_effect {
	RK_MPP_RESET_NONE,
	RK_MPP_RESET_TRANSLATIONS_LOST,
	RK_MPP_RESET_TERMINALLY_ISOLATED,
};

struct rk_mpp_msg_v1 {
	__u32 cmd;
	__u32 flags;
	__u32 size;
	__u32 offset;
	__u64 data_ptr;
};

#define RK_MPP_MSG_V1_ABI_SIZE			24
#define RK_MPP_MSG_V1_DATA_PTR_ABI_OFFSET	16
#define RK_MPP_BAT_MSG_ABI_SIZE		16
#define RK_MPP_BAT_MSG_RET_ABI_OFFSET		12

static_assert(sizeof(struct rk_mpp_msg_v1) == RK_MPP_MSG_V1_ABI_SIZE);
static_assert(offsetof(struct rk_mpp_msg_v1, data_ptr) ==
	      RK_MPP_MSG_V1_DATA_PTR_ABI_OFFSET);
static_assert(sizeof(struct mpp_bat_msg) == RK_MPP_BAT_MSG_ABI_SIZE);
static_assert(offsetof(struct mpp_bat_msg, ret) ==
	      RK_MPP_BAT_MSG_RET_ABI_OFFSET);
static_assert(_IOC_TYPE(MPP_IOC_CFG_V1) == MPP_IOC_MAGIC);
static_assert(_IOC_NR(MPP_IOC_CFG_V1) == 1);
static_assert(_IOC_DIR(MPP_IOC_CFG_V1) == _IOC_WRITE);
static_assert(_IOC_SIZE(MPP_IOC_CFG_V1) == sizeof(unsigned int));

struct rk_mpp_import {
	struct list_head link;
	struct rk_mpp_service *srv;
	int fd;
	struct device *dev;
	struct dma_buf *dmabuf;
	struct dma_buf_attachment *attach;
	struct sg_table *sgt;
	dma_addr_t iova;
	refcount_t refs;
};

struct rk_mpp_rcb_desc {
	u32 index;
	u32 size;
};

struct rk_mpp_codec_info_elem {
	__u32 type;
	__u32 flag;
	__u64 data;
};

struct rk_mpp_codec_info_state {
	u32 flag;
	u64 val;
};

enum rk_mpp_job_state {
	RK_MPP_JOB_STAGED,
	RK_MPP_JOB_ACTIVE,
	RK_MPP_JOB_DONE,
};

enum rk_mpp_activation_slot_state {
	RK_MPP_ACTIVATION_UNINSTALLED,
	RK_MPP_ACTIVATION_SLOTTED,
	RK_MPP_ACTIVATION_CLAIMED,
	RK_MPP_ACTIVATION_SUPERSEDED,
	RK_MPP_ACTIVATION_RETIRED,
	RK_MPP_ACTIVATION_QUARANTINED,
};

enum rk_mpp_activation_resource_state {
	RK_MPP_ACTIVATION_RESOURCES_PRISTINE,
	RK_MPP_ACTIVATION_RESOURCES_OWNED,
	RK_MPP_ACTIVATION_RESOURCES_HANDED_OFF,
	RK_MPP_ACTIVATION_RESOURCES_DRAINED,
	RK_MPP_ACTIVATION_RESOURCES_QUARANTINED,
};

enum rk_mpp_activation_closure_state {
	RK_MPP_ACTIVATION_CLOSURE_NONE,
	RK_MPP_ACTIVATION_CLOSURE_PENDING,
	RK_MPP_ACTIVATION_CLOSURE_RETIRED,
	RK_MPP_ACTIVATION_CLOSURE_QUARANTINED,
};

enum rk_mpp_activation_retirement_scope {
	RK_MPP_ACTIVATION_RETIREMENT_NONE,
	RK_MPP_ACTIVATION_RETIREMENT_CORE,
	RK_MPP_ACTIVATION_RETIREMENT_CCU_GROUP,
};

enum rk_mpp_activation_terminal_observation {
	RK_MPP_ACTIVATION_OBSERVATION_NONE,
	RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED,
	RK_MPP_ACTIVATION_OBSERVATION_IRQ_ACCEPTED,
	RK_MPP_ACTIVATION_OBSERVATION_CCU_DONE_ACCEPTED,
	RK_MPP_ACTIVATION_OBSERVATION_COUNT,
};

enum rk_mpp_activation_transition_reason {
	RK_MPP_TRANSITION_NONE,
	RK_MPP_TRANSITION_START_FAILURE,
	RK_MPP_TRANSITION_IRQ,
	RK_MPP_TRANSITION_CCU_DONE,
	RK_MPP_TRANSITION_TIMEOUT,
	RK_MPP_TRANSITION_IOMMU_FAULT,
	RK_MPP_TRANSITION_SESSION_RESET,
	RK_MPP_TRANSITION_SESSION_CLOSE,
	RK_MPP_TRANSITION_REMOVE,
	RK_MPP_TRANSITION_SHUTDOWN,
	RK_MPP_TRANSITION_CCU_DEPENDENT_ABORT,
	RK_MPP_TRANSITION_RETRY_REPLACED,
	RK_MPP_TRANSITION_COUNT,
};

enum rk_mpp_iommu_provider {
	RK_MPP_IOMMU_NONE,
	RK_MPP_IOMMU_ROCKCHIP,
	RK_MPP_IOMMU_VSI,
};

enum rk_mpp_debug_event_type {
	RK_MPP_DEBUG_REQUEST_FAIL,
	RK_MPP_DEBUG_SELECT_FAIL,
	RK_MPP_DEBUG_TRANSLATE_FAIL,
	RK_MPP_DEBUG_RCB_FAIL,
	RK_MPP_DEBUG_SUBMIT_FAIL,
	RK_MPP_DEBUG_POLL_FAIL,
	RK_MPP_DEBUG_QUEUED,
	RK_MPP_DEBUG_DISPATCH,
	RK_MPP_DEBUG_STARTED,
	RK_MPP_DEBUG_IRQ,
	RK_MPP_DEBUG_DONE,
	RK_MPP_DEBUG_TIMEOUT,
	RK_MPP_DEBUG_IOMMU_FAULT,
	RK_MPP_DEBUG_ABORT,
	RK_MPP_DEBUG_SPURIOUS_IRQ,
};

enum rk_mpp_debug_client {
	RK_MPP_DEBUG_CLIENT_AV1,
	RK_MPP_DEBUG_CLIENT_RKVDEC,
	RK_MPP_DEBUG_CLIENT_RKVENC,
	RK_MPP_DEBUG_CLIENT_COUNT,
};

#define RK_MPP_DEBUG_TRACE_LIFECYCLE	BIT(0)
#define RK_MPP_DEBUG_TRACE_IRQ		BIT(1)
#define RK_MPP_DEBUG_TRACE_ERROR		BIT(2)

struct rk_mpp_debug_event {
	u64 seq;
	u64 timestamp_ns;
	u64 data;
	u32 session_id;
	u32 job_id;
	u32 client_type;
	u32 irq_status;
	s32 core_id;
	s32 result;
	u8 type;
	char hw_name[20];
	char dev_name[32];
};

struct rk_mpp_backend_ops;
struct rk_mpp_activation;
struct rk_mpp_job;
struct rk_mpp_hw;

/* Bounded hard-IRQ view; all fields are owned by hw->regs_lock. */
struct rk_mpp_irq_register_lease {
	u64 register_epoch;
	u64 register_generation;
};

struct rk_mpp_aux_irq_desc {
	const char *name;
	u8 index;
	irqreturn_t (*handler)(struct rk_mpp_hw *hw);
};

struct rk_mpp_aux_irq {
	struct rk_mpp_hw *hw;
	const struct rk_mpp_aux_irq_desc *desc;
	int irq;
	bool registered;
};

struct rk_mpp_rkvenc_dchs_entry {
	struct rk_mpp_job *job;
	u64 val;
	u8 txid_orig;
	u8 rxid_orig;
};

struct rk_mpp_rkvdec2_link_part {
	u16 table_word;
	u16 reg_word;
	u16 word_count;
};

struct rk_mpp_rkvdec2_link_info {
	u16 table_words;
	u16 next_word;
	u16 readback_word;
	s16 debug_word;
	s16 seg0_word;
	s16 seg1_word;
	s16 seg2_word;
	s16 second_en_word;
	u16 irq_status_word;
	u16 cycle_word;
	u8 write_part_count;
	u8 read_part_count;
	struct rk_mpp_rkvdec2_link_part write_parts[RK_MPP_RKVDEC_LINK_WRITE_PARTS];
	struct rk_mpp_rkvdec2_link_part read_parts[RK_MPP_RKVDEC_LINK_READ_PARTS];
	u32 irq_base;
	u32 err_mask;
};

struct rk_mpp_reg_region_desc {
	u32 abi_offset;
	u32 size;
};

struct rk_mpp_reg_layout {
	u32 region_count;
	struct rk_mpp_reg_region_desc regions[RK_MPP_MAX_REGIONS];
};

struct rk_mpp_av1_afbc_config {
	u32 format;
	u32 header_base;
	u32 payload_base;
	u32 input_size;
	u32 input_base;
	u32 input_stride;
	bool enabled;
};

struct rk_mpp_hw_match {
	const char *name;
	const char *alias;
	const char *ccu_compatible;
	enum rk_mpp_device_type type;
	bool contributes_support;
	bool requires_clocks;
	bool requires_core_mask;
	bool reset_requires_terminal_isolation;
	resource_size_t min_reg_size;
	const struct rk_mpp_reg_layout *reg_layout;
	const struct rk_mpp_aux_irq_desc *aux_irqs;
	u8 aux_irq_count;
	u32 expected_hw_id;
	const struct rk_mpp_backend_ops *ops;
};

struct rk_mpp_dma_group {
	struct list_head link;
	struct list_head members;
	struct iommu_group *group;
	struct iommu_domain *dma_domain;
	struct iommu_domain *isolate_domain;
	u32 member_count;
	bool isolated;
};

struct rk_mpp_service;
struct rk_mpp_reset_domain;
struct rk_mpp_hw;
struct rk_mpp_cluster;

struct rk_mpp_reset_backend_ops {
	int (*assert)(struct rk_mpp_reset_domain *domain,
		      struct rk_mpp_hw *hw);
	int (*deassert)(struct rk_mpp_reset_domain *domain,
			struct rk_mpp_hw *hw);
};

struct rk_mpp_rkvdec2_stop_core {
	struct rk_mpp_hw *hw;
	int bus_ret;
	int reset_assert_ret;
	int reset_deassert_ret;
	bool irq_disabled;
	bool reset_attempted;
	bool reset_asserted;
	bool reset_pulse_active;
};

struct rk_mpp_cluster_reset_request {
	struct rk_mpp_cluster *cluster;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_rkvdec2_stop_core *cores;
	u32 count;
};

struct rk_mpp_cluster_reset_result {
	u64 epoch;
	int ccu_assert_ret;
	int ccu_deassert_ret;
	bool ccu_reset_asserted;
};

struct rk_mpp_cluster_dma_set {
	struct rk_mpp_dma_group *groups[RK_MPP_CLUSTER_MAX_DMA_GROUPS];
	struct rk_mpp_hw *owners[RK_MPP_CLUSTER_MAX_DMA_GROUPS];
	u32 count;
};

/*
 * One reset/translation outcome. A zero function return means hardware is
 * quiesced enough for the caller to retire its current job; only reusable
 * permits another activation. Terminal isolation is therefore a successful
 * retirement proof, never a reusable recovery.
 */
struct rk_mpp_cluster_recovery_result {
	enum rk_mpp_reset_effect reset_effect;
	u64 reset_epoch;
	int reset_error;
	int refresh_error;
	int isolation_error;
	u32 dma_group_count;
	u32 dma_group_refresh_count;
	u32 dma_group_isolation_count;
	bool quiesced;
	bool reusable;
};

struct rk_mpp_activation_recovery_record {
	struct rk_mpp_cluster_recovery_result result;
	int status;
	bool valid;
};

/*
 * Immutable backend observation for a terminal that needed no recovery.
 * This fixes the attempt's terminal identity and policy decision; it is not
 * a reset, isolation, DMA-quiescence, or future-reuse proof.  RKVDEC records
 * its advisory BUS_IDLE poll separately so a later reclaimability gate cannot
 * mistake an accepted completion for a successful drain.
 */
struct rk_mpp_activation_observation_record {
	enum rk_mpp_activation_terminal_observation kind;
	u32 hw_status;
	int bus_idle_status;
	bool bus_idle_checked;
	bool valid;
};

/*
 * Immutable proof for a retry predecessor. The group record proves that the
 * old HARD-CCU descriptor chain and its DMA translations are retired. The
 * later per-core record decides whether the already-published successor may
 * restart; its failure does not invalidate the earlier retirement proof.
 */
struct rk_mpp_activation_closure {
	enum rk_mpp_activation_closure_state state;
	struct rk_mpp_activation_recovery_record group;
	struct rk_mpp_activation_recovery_record core;
	struct rk_mpp_activation_recovery_record terminal;
	enum rk_mpp_activation_retirement_scope terminal_scope;
	struct rk_mpp_activation_observation_record observation;
};

/*
 * One dereference-capable activation owner. A nonempty value owns exactly one
 * activation reference and one reference to the containing job. The copied
 * generation is immutable attempt identity, not a second generation owner.
 */
struct rk_mpp_activation_ref {
	struct rk_mpp_activation *activation;
	u64 generation;
};

/* Stack-local owning reference carried from retry publication to closure. */
struct rk_mpp_activation_retry_token {
	struct rk_mpp_activation_ref ref;
};

/*
 * Exact active-slot reference ownership. A nonempty token owns the one
 * activation/job reference pair transferred out of hw->active_ref. It may only
 * restore that pair, release it after cleanup, or transfer it to the service
 * quarantine list. Retry predecessor tokens use the separate owning type above
 * because their closure rules differ from ordinary terminal claims.
 */
struct rk_mpp_activation_claim_token {
	struct rk_mpp_activation_ref ref;
	enum rk_mpp_activation_transition_reason reason;
};

/*
 * Stable construction-time view of one explicit CCU topology. The service
 * owns these slots and their OF-node references; hardware members only borrow
 * the cluster pointer. Topology publication remains under service hw_lock.
 * The existing coordinator ccu_recovery_lock remains the provisional
 * transition lock until all admission and recovery callers migrate together.
 *
 * Reset domains and DMA groups deliberately remain separate owners. The
 * explicit CCU identity currently gives every member one construction-time
 * reset authority; DMA-group and IOMMU-domain relationships remain on the
 * member records, so the cluster does not claim those groupings are identical.
 */
struct rk_mpp_cluster {
	struct device_node *node;
	struct list_head members;
	struct rk_mpp_hw *coordinator;
	struct rk_mpp_reset_domain *reset_domain;
	enum rk_mpp_device_type member_type;
	u32 member_count;
	u32 core_count;
};

/*
 * One refcounted hold over the member-core power references selected for an
 * RKVDEC CCU chain.  A job owns one reference to the lease; when that job
 * leaves a nonempty coordinator chain, ownership moves to the next listed
 * job without changing the physical power references.  The final owner drops
 * every power and hardware reference exactly once.
 *
 * The coordinator's per-job power reference remains separate: every job that
 * publishes a descriptor owns that reference until its own teardown, while
 * this lease covers only the member cores that must remain powered for the
 * lifetime of the shared chain.
 */
struct rk_mpp_cluster_power_lease {
	refcount_t power_lease_refs;
	struct rk_mpp_cluster *power_lease_cluster;
	u32 power_lease_core_count;
	struct rk_mpp_hw *power_lease_cores[];
};

/*
 * Every backend lease whose lifetime is bounded by one hardware attempt.
 * The logical register image and imports remain job-owned because a retry
 * consumes the same immutable request.  Publication moves this whole record
 * from a hard-CCU predecessor to its successor under the retry transaction;
 * terminal drain clears it before the activation's storage is released.
 *
 * rkvdec_ccu_node deliberately remains in struct rk_mpp_job: the coordinator
 * list stores the stable logical job identity while the listed bit below says
 * which exact activation owns that membership.
 */
struct rk_mpp_activation_resources {
	struct rk_mpp_hw *rkvdec_ccu;
	u32 rkvdec_stream_addr;
	void *rkvdec_link_vaddr;
	dma_addr_t rkvdec_link_iova;
	u32 rkvdec_link_index;
	u32 rkvdec_ccu_core_work;
	u32 rkvdec_ccu_cfg_addr;
	u32 rkvdec_ccu_link_mode;
	u32 rkvdec_ccu_ctrl;
	u32 rkvdec_ccu_work;
	u32 rkvdec_ccu_cfg_done;
	u32 rkvenc_dchs_core_id;
	u32 rkvenc_dchs_value;
	struct rk_mpp_cluster_power_lease *rkvdec_ccu_power_lease;
	bool rkvdec_link_active;
	bool rkvdec_ccu_listed;
	bool rkvdec_ccu_desc_valid;
	bool rkvdec_ccu_powered;
	bool rkvdec_ccu_started;
	bool rkvenc_dchs_active;
	bool rkvenc_dchs_override_valid;
	u64 hw_start_ns;
	u64 hw_elapsed_ns;
};

/*
 * Attempt identity owned by one admitted job. The list/base reference keeps
 * storage alive, while every dereference-capable external owner carries a
 * typed activation reference paired with a containing-job reference. The
 * first object is embedded in the job and every hard-CCU retry allocates a
 * distinct successor, so a timeout worker never observes reused storage.
 */
struct rk_mpp_activation {
	refcount_t refs;
	struct list_head job_link;
	struct list_head quarantine_link;
	struct rk_mpp_job *job;
	struct rk_mpp_hw *selected_hw;
	enum rk_mpp_activation_slot_state slot_state;
	enum rk_mpp_activation_resource_state resource_state;
	enum rk_mpp_activation_transition_reason transition_reason;
	u32 reason_mask;
	u32 reason_result_mask;
	int reason_result[RK_MPP_TRANSITION_COUNT];
	bool outcome_finalized;
	u64 generation;
	unsigned long watchdog_deadline;
	bool watchdog_deadline_valid;
	struct rk_mpp_activation_closure closure;
	struct rk_mpp_activation_resources resources;
};

static struct rk_mpp_job *
rk_mpp_activation_job(const struct rk_mpp_activation *activation)
{
	return activation ? activation->job : NULL;
}

struct rk_mpp_hw {
	struct list_head link;
	struct list_head fault_link;
	struct list_head dma_group_link;
	struct list_head reset_domain_link;
	struct list_head cluster_link;
	struct device *dev;
	struct rk_mpp_service *srv;
	const struct rk_mpp_hw_match *match;
	struct rk_mpp_dma_group *dma_group;
	struct rk_mpp_cluster *cluster;
	struct device_node *iommu_node;
	struct iommu_domain *iommu_domain;
	void __iomem *regs[RK_MPP_MAX_HW_REGS];
	resource_size_t reg_size[RK_MPP_MAX_HW_REGS];
	struct clk_bulk_data *clks;
	u32 *normal_rates;
	struct reset_control *resets;
	/*
	 * Nonzero while this core's reset line is being pulsed.  Set and
	 * cleared inside the reset-domain transaction, and read by
	 * rk_mpp_hw_power_on() under that same lock, so with the lock doing its
	 * job it can never be
	 * observed set: reset_deassert_contended_count staying at zero is the
	 * regression signal that the serialization still holds.
	 */
	atomic_t reset_pulse_active;
	/*
	 * Stable reset-domain construction owner for this device. CCU members and their
	 * coordinator share the domain keyed by the coordinator node; standalone
	 * devices use their own node. Published before runtime PM/read-ID and
	 * cleared only after remove has drained every operation.
	 * Single-target power deassert and recovery pulse use its transaction
	 * state; hard-CCU force-stop validates its pinned participants through
	 * the cluster and records the whole physical pulse as one epoch.
	 */
	struct rk_mpp_reset_domain *reset_domain;
	struct delayed_work timeout_work;
	struct work_struct iommu_fault_work;
	struct mutex run_lock; /* serializes start, abort, timeout, and completion */
	struct mutex ccu_recovery_lock; /* serializes shared-CCU recovery/admission */
	spinlock_t lock;
	raw_spinlock_t aux_lock; /* hard/thread IRQ auxiliary MMIO and state */
	struct rk_mpp_activation_ref active_ref;
	struct rk_mpp_activation_ref timeout_ref;
	/*
	 * Nonzero exactly while this core's clocks are running. The hard IRQ
	 * dispatcher holds regs_lock across the whole backend handler, and
	 * rk_mpp_hw_power_off() takes it before gating the clocks, so a
	 * handler can never be mid-MMIO when they go down.
	 *
	 * This needs its own lock rather than hw->lock, which the backend
	 * handlers take themselves, and it cannot be atomic power_count: that
	 * answers whether the core is powered but gives the handler no way to
	 * hold the answer still for the duration of a register read.
	 */
	raw_spinlock_t regs_lock; /* regs_live_count vs. hard-IRQ MMIO */
	unsigned int regs_live_count;
	bool register_lease_live;
	u64 register_reset_epoch;
	u64 register_lease_epoch;
	u64 register_lease_generation;
	u64 activation_generation_seq;
	bool irq_lease_recorded;
	u64 irq_reset_epoch;
	u64 irq_generation;
	u64 iommu_fault_generation;
	u64 av1_afbc_armed_generation;
	u64 av1_afbc_status_generation;
	u64 av1_start_ns;
	u64 av1_afbc_status_ns;
	u64 av1_vcd_irq_ns;
	atomic_t irq_disable_depth;
	atomic_t power_count;
	struct device_node *ccu_node;
	struct list_head rkvdec_ccu_jobs;
	u32 taskqueue_node;
	u32 task_capacity;
	u32 core_mask;
	u32 rkvdec_ccu_mode;
	u32 irq_status;
	u32 hw_id;
	void *rcb_vaddr;
	dma_addr_t rcb_iova;
	size_t rcb_size;
	struct rk_mpp_rcb_desc rcb_descs[RK_MPP_MAX_RCB_ELEMS];
	u32 rcb_count;
	void *rkvdec_link_vaddr;
	dma_addr_t rkvdec_link_iova;
	unsigned long *rkvdec_link_used;
	u32 rkvdec_link_node_size;
	u32 rkvdec_link_capacity;
	u32 rcb_min_width;
	refcount_t refs;
	atomic_t queued_job_count;
	struct completion released;
	int num_regs;
	int num_clks;
	int irq;
	int core_id;
	struct rk_mpp_aux_irq aux_irqs[RK_MPP_MAX_AUX_IRQS];
	u8 aux_irq_count;
	enum rk_mpp_iommu_provider iommu_provider;
	bool iommu_fault_handler_registered;
	bool iommu_fault_pending;
	bool irq_registered;
	bool aux_irqs_active;
	bool online;
	bool suspend_was_online;
	bool suspend_irq_disabled;
	bool suspend_fault_handler_unregistered;
	bool recovery_failed;
	bool terminally_stopped;
	bool terminal_power_drained;
	bool genpd_attached;
};

/*
 * Phase-3 activation slot owner. Callers retain the existing hw->lock,
 * run_lock, job-reference, timeout, IRQ-status, and fault-state ordering.
 * The active and timeout slots name exact activation records while each
 * existing reference continues to pin the containing job; when both slots
 * name the same record, they own two independent job references. Hard-CCU
 * retry publishes a fresh record and retains every predecessor until final
 * job release, so a detached timeout never observes reused storage. A claim
 * token owns the active slot's transferred job reference until exact restore,
 * proof-backed retirement, or fail-closed quarantine. The common completion
 * tail drains activation resources and closes reason arbitration before
 * publishing the logical job result.
 */
static struct rk_mpp_activation *
rk_mpp_hw_active_activation_locked(const struct rk_mpp_hw *hw)
{
	lockdep_assert_held(&hw->lock);

	return hw->active_ref.activation;
}

static struct rk_mpp_job *
rk_mpp_hw_active_job_locked(const struct rk_mpp_hw *hw)
{
	return rk_mpp_activation_job(rk_mpp_hw_active_activation_locked(hw));
}

static u64 rk_mpp_activation_install_locked(struct rk_mpp_hw *hw,
					    struct rk_mpp_activation *activation);

static u64 rk_mpp_hw_active_generation_locked(const struct rk_mpp_hw *hw)
{
	struct rk_mpp_activation *activation;

	lockdep_assert_held(&hw->lock);
	activation = rk_mpp_hw_active_activation_locked(hw);

	if (!activation)
		return 0;
	if (WARN_ON_ONCE(hw->active_ref.generation != activation->generation))
		return 0;

	return hw->active_ref.generation;
}

static u64 rk_mpp_hw_advance_active_generation_locked(struct rk_mpp_hw *hw)
{
	lockdep_assert_held(&hw->lock);

	hw->activation_generation_seq++;
	if (!hw->activation_generation_seq)
		hw->activation_generation_seq++;

	return hw->activation_generation_seq;
}

static struct rk_mpp_activation *
rk_mpp_hw_claim_active_locked(struct rk_mpp_hw *hw,
			      struct rk_mpp_activation *match,
			      u64 generation,
			      enum rk_mpp_activation_transition_reason reason,
			      struct rk_mpp_activation_claim_token *token);
static bool rk_mpp_hw_restore_active_locked(struct rk_mpp_hw *hw,
					    struct rk_mpp_activation_claim_token *token);
static bool
rk_mpp_activation_ref_empty(const struct rk_mpp_activation_ref *ref);
static bool
rk_mpp_activation_ref_valid(const struct rk_mpp_activation_ref *ref);
static bool
rk_mpp_activation_ref_get(struct rk_mpp_activation_ref *ref,
			  struct rk_mpp_activation *activation);
static bool
rk_mpp_activation_ref_clone(struct rk_mpp_activation_ref *dst,
			    const struct rk_mpp_activation_ref *src);
static bool
rk_mpp_activation_ref_move(struct rk_mpp_activation_ref *dst,
			   struct rk_mpp_activation_ref *src);
static bool rk_mpp_activation_ref_put(struct rk_mpp_activation_ref *ref);
static bool
rk_mpp_activation_refs_released(const struct rk_mpp_activation *activation);

/*
 * The raw register lease is published immediately before a START doorbell and
 * invalidated before any reset write or final clock gate. Hard IRQ may only
 * touch MMIO while this snapshot is live; a nonzero generation additionally
 * binds a direct-core interrupt to the active slot that published it. HARD CCU
 * members use generation zero because descriptor ownership belongs to the
 * coordinator chain rather than to the physical core that raises the IRQ.
 */
static void
rk_mpp_hw_invalidate_register_lease_locked(struct rk_mpp_hw *hw, u64 epoch)
{
	lockdep_assert_held(&hw->regs_lock);

	if (epoch)
		hw->register_reset_epoch = epoch;
	hw->register_lease_live = false;
	hw->register_lease_epoch = hw->register_reset_epoch;
	hw->register_lease_generation = 0;
}

static void rk_mpp_hw_invalidate_register_lease(struct rk_mpp_hw *hw,
						u64 epoch)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&hw->regs_lock, flags);
	rk_mpp_hw_invalidate_register_lease_locked(hw, epoch);
	raw_spin_unlock_irqrestore(&hw->regs_lock, flags);
}

static int
rk_mpp_hw_publish_register_lease_locked(struct rk_mpp_hw *hw, u64 generation)
{
	lockdep_assert_held(&hw->regs_lock);

	if (!hw->regs_live_count)
		return -ENODEV;

	hw->register_lease_epoch = hw->register_reset_epoch;
	hw->register_lease_generation = generation;
	hw->register_lease_live = true;

	return 0;
}

static int
rk_mpp_hw_publish_register_lease(struct rk_mpp_hw *hw, u64 generation)
{
	unsigned long flags;
	int ret;

	raw_spin_lock_irqsave(&hw->regs_lock, flags);
	ret = rk_mpp_hw_publish_register_lease_locked(hw, generation);
	raw_spin_unlock_irqrestore(&hw->regs_lock, flags);

	return ret;
}

static bool
rk_mpp_hw_irq_register_lease_snapshot_locked(struct rk_mpp_hw *hw,
					     struct rk_mpp_irq_register_lease *lease)
{
	unsigned long flags;
	bool lease_current = true;

	lockdep_assert_held(&hw->regs_lock);
	if (!hw->regs_live_count || !hw->register_lease_live)
		return false;

	lease->register_epoch = hw->register_lease_epoch;
	lease->register_generation = hw->register_lease_generation;
	if (!lease->register_generation)
		return true;

	spin_lock_irqsave(&hw->lock, flags);
	if (!rk_mpp_hw_active_job_locked(hw) ||
	    rk_mpp_hw_active_generation_locked(hw) !=
		    lease->register_generation)
		lease_current = false;
	spin_unlock_irqrestore(&hw->lock, flags);

	return lease_current;
}

static void rk_mpp_hw_clear_irq_record_locked(struct rk_mpp_hw *hw)
{
	lockdep_assert_held(&hw->lock);

	hw->irq_status = 0;
	hw->irq_lease_recorded = false;
	hw->irq_reset_epoch = 0;
	hw->irq_generation = 0;
}

static bool
rk_mpp_hw_irq_record_current_locked(const struct rk_mpp_hw *hw)
{
	lockdep_assert_held(&hw->regs_lock);
	lockdep_assert_held(&hw->lock);

	if (!hw->irq_lease_recorded)
		return false;
	if (!hw->regs_live_count || !hw->register_lease_live ||
	    hw->irq_reset_epoch != hw->register_lease_epoch ||
	    hw->irq_generation != hw->register_lease_generation)
		return false;
	if (hw->irq_generation &&
	    (!rk_mpp_hw_active_job_locked(hw) ||
	     rk_mpp_hw_active_generation_locked(hw) != hw->irq_generation))
		return false;

	return true;
}

static void
rk_mpp_hw_record_irq_status(struct rk_mpp_hw *hw,
			    const struct rk_mpp_irq_register_lease *lease,
			    u32 status)
{
	unsigned long flags;

	lockdep_assert_held(&hw->regs_lock);
	if (!status)
		return;

	spin_lock_irqsave(&hw->lock, flags);
	if (hw->irq_status && hw->irq_lease_recorded &&
	    (hw->irq_reset_epoch != lease->register_epoch ||
	     hw->irq_generation != lease->register_generation))
		rk_mpp_hw_clear_irq_record_locked(hw);
	hw->irq_status |= status;
	hw->irq_lease_recorded = true;
	hw->irq_reset_epoch = lease->register_epoch;
	hw->irq_generation = lease->register_generation;
	spin_unlock_irqrestore(&hw->lock, flags);
}

static bool rk_mpp_hw_take_irq_status(struct rk_mpp_hw *hw, u32 *irq_status)
{
	unsigned long regs_flags;
	unsigned long flags;
	bool lease_current;

	raw_spin_lock_irqsave(&hw->regs_lock, regs_flags);
	spin_lock_irqsave(&hw->lock, flags);
	lease_current = rk_mpp_hw_irq_record_current_locked(hw);
	if (irq_status)
		*irq_status = lease_current ? hw->irq_status : 0;
	rk_mpp_hw_clear_irq_record_locked(hw);
	spin_unlock_irqrestore(&hw->lock, flags);
	raw_spin_unlock_irqrestore(&hw->regs_lock, regs_flags);

	return lease_current;
}

/*
 * One stable construction object per immutable reset topology identity. The
 * service owns the table and its OF-node references; members join and leave
 * under the domain lock, while slots are never compacted. Single-target reset
 * operations and cluster-validated hard-CCU group pulses own state/epoch here.
 * The reset mutex is the innermost sleepable leaf: no callback, allocation,
 * PM operation, or logging may move under it. The sole nested lock is the
 * hard-IRQ-safe register lease lock, held briefly to revoke register access
 * before the first reset write; no path acquires a reset mutex under it.
 */
struct rk_mpp_reset_domain {
	struct device_node *node;
	const struct rk_mpp_reset_backend_ops *backend_ops;
	void *backend_data;
	struct mutex lock;
	struct list_head members;
	struct rk_mpp_hw *reset_domain_responsible;
	enum rk_mpp_reset_domain_state reset_domain_state;
	u64 reset_domain_epoch;
	u32 reset_domain_member_count;
};

struct rk_mpp_service {
	struct miscdevice miscdev;
	struct dentry *debugfs_root;
	struct proc_dir_entry *procfs_root;
	struct mutex hw_lock;
	/* Reset-domain slots are added under hw_lock and never compacted. */
	struct rk_mpp_reset_domain reset_domains[RK_MPP_MAX_RESET_DOMAINS];
	u32 reset_domain_count;
	/* Cluster slots are added under hw_lock and never compacted. */
	struct rk_mpp_cluster clusters[RK_MPP_MAX_CLUSTERS];
	u32 cluster_count;
	struct mutex dma_group_lock;
	struct mutex sched_lock; /* protects queued_jobs and dispatch stamps */
	struct mutex quarantine_lock; /* protects quarantined_activations */
	/*
	 * Lock order: core run_lock -> rkvenc_dchs_lifecycle_lock ->
	 * rkvenc_dchs_lock. Serializes a consumer's DCHS patch-through-START
	 * window against producer reset, completion, and power-off.
	 */
	struct mutex rkvenc_dchs_lifecycle_lock;
	spinlock_t fault_lock; /* protects fault_hws in fault handler context */
	spinlock_t rkvenc_dchs_lock;
	/*
	 * Protects the recent-event ring. Raw because hard IRQ handlers
	 * append events (e.g. the AV1 AFBC ack path): every section under
	 * this lock must remain a bounded slot copy — no allocation, no
	 * callbacks, no unbounded work may ever move under it.
	 */
	raw_spinlock_t debug_lock;
	struct list_head hw_list;
	struct list_head dma_groups;
	struct list_head fault_hws;
	struct list_head queued_jobs;
	struct list_head quarantined_activations;
	/*
	 * Bumped at the start of every scheduler scan, under sched_lock.
	 * Compared against each session's sched_defer_stamp so one scan can
	 * mark a session whose head job could not start and refuse to start
	 * any later job of that session behind it.
	 */
	u64 sched_scan_stamp;
	struct work_struct sched_work;
	atomic_t ioctl_count;
	atomic_t unsupported_count;
	atomic_t rejected_job_count;
	atomic_t import_count;
	atomic_t submitted_job_count;
	atomic_t scheduled_job_count;
	atomic_t scheduled_core_count[RK_MPP_DEBUG_CLIENT_COUNT]
					     [RK_MPP_CORE_COUNTER_COUNT];
	atomic_t dispatched_job_count;
	atomic_t dispatched_core_count[RK_MPP_DEBUG_CLIENT_COUNT]
					      [RK_MPP_CORE_COUNTER_COUNT];
	atomic_t started_job_count;
	atomic_t completed_job_count;
	atomic_t failed_job_count;
	atomic_t aborted_job_count;
	atomic_t reset_count;
	atomic_t reset_core_count[RK_MPP_DEBUG_CLIENT_COUNT]
					 [RK_MPP_CORE_COUNTER_COUNT];
	atomic_t recovery_failure_count;
	atomic_t quarantine_count;
	atomic_t reset_deassert_contended_count;
	atomic_t reset_deassert_count;
	atomic_t reset_deassert_core_count[RK_MPP_DEBUG_CLIENT_COUNT]
						  [RK_MPP_CORE_COUNTER_COUNT];
	atomic_t irq_count;
	atomic_t spurious_irq_count;
	atomic_t rkvdec_bus_not_idle_count;
	atomic_t started_core_count[RK_MPP_DEBUG_CLIENT_COUNT]
					   [RK_MPP_CORE_COUNTER_COUNT];
	atomic64_t hw_total_ns;
	atomic64_t hw_max_ns;
	atomic64_t hw_total_core_ns[RK_MPP_DEBUG_CLIENT_COUNT]
					   [RK_MPP_CORE_COUNTER_COUNT];
	atomic64_t hw_max_core_ns[RK_MPP_DEBUG_CLIENT_COUNT]
					 [RK_MPP_CORE_COUNTER_COUNT];
	atomic_t queued_job_count;
	atomic_t timeout_count;
	atomic_t iommu_fault_count;
	atomic_t iommu_refresh_count;
	atomic_t iommu_idle_fault_count;
	atomic_t av1_afbc_irq_count;
	atomic_t av1_afbc_prestart_status_count;
	atomic_t av1_afbc_stale_status_timeout_count;
	atomic_t av1_afbc_before_vcd_count;
	atomic_t av1_afbc_after_vcd_count;
	atomic_t av1_afbc_observed_at_vcd_count;
	atomic_t av1_afbc_not_observed_at_vcd_count;
	atomic_t av1_afbc_observed_at_quiesce_count;
	atomic_t av1_afbc_not_observed_at_quiesce_count;
	atomic_t av1_reset_idle_unproven_count;
	atomic64_t av1_vcd_to_afbc_observed_max_ns;
	atomic_t next_session_id;
	struct rk_mpp_debug_event *debug_events;
	u64 debug_event_next_seq;
	u32 debug_event_head;
	u32 debug_event_count;
	u32 debug_trace_mask;
	struct rk_mpp_rkvenc_dchs_entry rkvenc_dchs[RK_MPP_RKVENC_MAX_DCHS_CORES];
	u32 hw_support;
	u32 bound_hw_count;
	u32 core_select_seq;
	bool debug_ready;
};

struct rk_mpp_session {
	struct rk_mpp_service *srv;
	struct mutex lock;
	struct mutex explicit_map_lock; /* serializes DMA mappings and affinity */
	struct list_head imports;
	struct list_head active_jobs;
	wait_queue_head_t wait;
	/*
	 * Bumped (then wait is woken) after every poll-visible state change.
	 * Poll paths snapshot it before their locked check and sleep on it
	 * changing, so the wait_event predicate never has to take
	 * session->lock with the task state already set to !TASK_RUNNING.
	 */
	atomic64_t poll_seq;
	refcount_t refs;
	u32 client_type;
	u16 trans_table[RK_MPP_MAX_REG_TRANS_NUM];
	u32 trans_count;
	u32 id;
	u32 next_job_id;
	u32 active_job_count;
	u64 state_seq;
	/* Protected by srv->sched_lock; see rk_mpp_scheduler_take_job(). */
	struct rk_mpp_activation *rkvdec_dispatch_owner;
	/*
	 * Scheduler scan stamp, written and read only under srv->sched_lock.
	 * Set to the current scan's sched_scan_stamp when a queued job of
	 * this session is passed over, so the same scan cannot start a later
	 * job of the session ahead of it.
	 */
	u64 sched_defer_stamp;
	struct device *explicit_map_dev;
	struct rk_mpp_rcb_desc rcb_descs[RK_MPP_MAX_RCB_ELEMS];
	u32 rcb_count;
	struct rk_mpp_codec_info_state codec_info[RK_MPP_CODEC_INFO_MAX];
	bool initialized;
};

struct rk_mpp_job_req {
	struct mpp_request req;
	void *payload;
};

struct rk_mpp_reg_offset {
	u32 index;
	u32 offset;
};

struct rk_mpp_reg_binding {
	u32 index;
	u32 offset;
	struct rk_mpp_import *import;
};

struct rk_mpp_kernel_reg_binding {
	u32 index;
	dma_addr_t iova;
};

struct rk_mpp_reg_region {
	u32 *regs;
	u32 reg_words;
	u32 reg_bytes;
};

struct rk_mpp_reg_image {
	union {
		struct rk_mpp_reg_region regions[RK_MPP_MAX_REGIONS];
		/*
		 * Region zero is the complete RKVENC2/RKVDEC2 image.  Keep the
		 * direct names while those mature single-region backends move
		 * incrementally to the region helpers.
		 */
		struct {
			u32 *regs;
			u32 reg_words;
			u32 reg_bytes;
		};
	};
	struct mpp_request read_reqs[RK_MPP_MAX_REG_REQS];
	u32 read_req_count;
	struct rk_mpp_reg_offset offsets[RK_MPP_MAX_REG_TRANS_NUM];
	u32 offset_count;
	struct rk_mpp_reg_binding *bindings;
	u32 binding_count;
	u32 binding_capacity;
	struct rk_mpp_kernel_reg_binding
		kernel_bindings[RK_MPP_MAX_RCB_ELEMS];
	u32 kernel_binding_count;
	struct rk_mpp_rcb_desc rcb_descs[RK_MPP_MAX_RCB_ELEMS];
	u32 rcb_count;
	u32 rkvdec_perf_sel[RK_MPP_RKVDEC_PERF_SEL_NUM];
	bool translated;
	/*
	 * Register index that failed translation or offset apply, or -1.
	 * The deepest helper that rejects a register records the index here
	 * so the single translate-fail event names the offending register
	 * instead of the image size.  First failure wins; the helpers return
	 * immediately, so later indices cannot be more relevant.
	 */
	s32 fail_index;
};

enum rk_mpp_reg_builder_state {
	RK_MPP_REG_BUILDER_OPEN,
	RK_MPP_REG_BUILDER_SEALED,
};

struct rk_mpp_reg_builder {
	struct rk_mpp_reg_image image;
	enum rk_mpp_reg_builder_state state;
};

struct rk_mpp_reg_result {
	struct rk_mpp_reg_region regions[RK_MPP_MAX_REGIONS];
	u32 rkvdec_perf_sel[RK_MPP_RKVDEC_PERF_SEL_NUM];
};

struct rk_mpp_trans_table {
	const u16 *regs;
	u32 count;
};

struct rk_mpp_backend_ops {
	int (*validate)(struct rk_mpp_job *job,
			const struct rk_mpp_reg_image *image);
	int (*submit)(struct rk_mpp_job *job,
		      const struct rk_mpp_reg_image *image);
	irqreturn_t (*irq)(struct rk_mpp_hw *hw,
			   const struct rk_mpp_irq_register_lease *lease);
	irqreturn_t (*thread)(struct rk_mpp_hw *hw);
	void (*quiesce_aux_irqs)(struct rk_mpp_hw *hw);
};

struct rk_mpp_job {
	struct list_head link;
	struct list_head session_link;
	struct list_head sched_link;
	/*
	 * Private to a running abort sweep.  It must not reuse sched_link:
	 * list_empty(&job->sched_link) is what rk_mpp_job_dequeue() uses to
	 * decide it owns the queue reference, so parking an already-unqueued
	 * job back on sched_link would let a concurrent dequeue drop a
	 * reference the sweep owns.
	 */
	struct list_head abort_link;
	struct list_head rkvdec_ccu_node;
	struct list_head activations;
	struct rk_mpp_session *session;
	struct rk_mpp_activation activation_storage;
	struct rk_mpp_activation *current_activation;
	enum rk_mpp_job_state state;
	refcount_t refs;
	u64 session_seq;
	u32 id;
	u32 client_type;
	u32 req_cnt;
	u32 set_cnt;
	u32 poll_cnt;
	u32 flags;
	int result;
	bool poll_irq;
	bool canceled;
	bool rkvenc_slice_mode;
	bool rkvenc_slice_done;
	u32 rkvenc_slice_carry; /* length of records the fifo had no room for */
	bool rkvenc_bs_overflow; /* under the core's run_lock */
	bool av1_afbc_enabled;
	bool session_initialized;
	u64 queued_ns;
	spinlock_t rkvenc_slice_lock;
	DECLARE_KFIFO(rkvenc_slice_fifo, u32, RK_MPP_RKVENC_MAX_SLICE_FIFO);
	struct mpp_request poll_req;
	u16 trans_table[RK_MPP_MAX_REG_TRANS_NUM];
	u32 trans_count;
	struct rk_mpp_codec_info_state codec_info[RK_MPP_CODEC_INFO_MAX];
	struct rk_mpp_reg_builder reg_builder;
	struct rk_mpp_reg_result reg_result;
	struct rk_mpp_import **imports;
	u32 import_count;
	u32 import_capacity;
	struct rk_mpp_job_req reqs[RK_MPP_MAX_MSG_NUM];
};

static int rk_mpp_reg_builder_require_open(struct rk_mpp_job *job)
{
	return job->reg_builder.state == RK_MPP_REG_BUILDER_OPEN ? 0 : -EPERM;
}

static void rk_mpp_reg_result_release(struct rk_mpp_reg_result *result)
{
	u32 i;

	for (i = 0; i < RK_MPP_MAX_REGIONS; i++) {
		kfree(result->regions[i].regs);
		memset(&result->regions[i], 0, sizeof(result->regions[i]));
	}
	memset(result->rkvdec_perf_sel, 0,
	       sizeof(result->rkvdec_perf_sel));
}

static const struct rk_mpp_reg_image *
rk_mpp_reg_builder_seal(struct rk_mpp_job *job)
{
	struct rk_mpp_reg_image *image = &job->reg_builder.image;
	u32 i;

	if (job->reg_builder.state == RK_MPP_REG_BUILDER_SEALED)
		return image;
	if (rk_mpp_reg_builder_require_open(job))
		return ERR_PTR(-EPERM);

	for (i = 0; i < RK_MPP_MAX_REGIONS; i++) {
		struct rk_mpp_reg_region *dst = &job->reg_result.regions[i];
		const struct rk_mpp_reg_region *src = &image->regions[i];

		dst->reg_words = src->reg_words;
		dst->reg_bytes = src->reg_bytes;
		if (!src->reg_bytes)
			continue;
		if (!src->regs) {
			rk_mpp_reg_result_release(&job->reg_result);
			return ERR_PTR(-EINVAL);
		}
		dst->regs = kmemdup(src->regs, src->reg_bytes, GFP_KERNEL);
		if (!dst->regs) {
			rk_mpp_reg_result_release(&job->reg_result);
			return ERR_PTR(-ENOMEM);
		}
	}

	/* Publish the complete image before making the SEALED state visible. */
	smp_store_release(&job->reg_builder.state,
			  RK_MPP_REG_BUILDER_SEALED);

	return image;
}

static const struct rk_mpp_reg_image *
rk_mpp_job_sealed_image(const struct rk_mpp_job *job)
{
	/* Pair with the builder's release publication after the final write. */
	if (smp_load_acquire(&job->reg_builder.state) !=
	    RK_MPP_REG_BUILDER_SEALED)
		return ERR_PTR(-EPERM);

	return &job->reg_builder.image;
}

static __always_inline struct rk_mpp_activation_resources *
rk_mpp_job_resources(const struct rk_mpp_job *job)
{
	struct rk_mpp_activation *activation =
		READ_ONCE(job->current_activation);

	return &activation->resources;
}

static void
rk_mpp_activation_storage_init(struct rk_mpp_activation *activation,
			       struct rk_mpp_job *job)
{
	refcount_set(&activation->refs, 1);
	INIT_LIST_HEAD(&activation->job_link);
	INIT_LIST_HEAD(&activation->quarantine_link);
	activation->job = job;
	activation->selected_hw = NULL;
	activation->slot_state = RK_MPP_ACTIVATION_UNINSTALLED;
	activation->resource_state = RK_MPP_ACTIVATION_RESOURCES_PRISTINE;
	activation->transition_reason = RK_MPP_TRANSITION_NONE;
	activation->reason_mask = 0;
	activation->reason_result_mask = 0;
	memset(activation->reason_result, 0,
	       sizeof(activation->reason_result));
	activation->outcome_finalized = false;
	activation->generation = 0;
	activation->watchdog_deadline = 0;
	activation->watchdog_deadline_valid = false;
	memset(&activation->closure, 0, sizeof(activation->closure));
	memset(&activation->resources, 0, sizeof(activation->resources));
}

static bool
rk_mpp_activation_closure_pristine(const struct rk_mpp_activation *activation)
{
	return activation &&
	       !memchr_inv(&activation->closure, 0,
			    sizeof(activation->closure));
}

static bool
rk_mpp_activation_observation_pristine(const struct rk_mpp_activation *activation)
{
	return activation->closure.observation.kind ==
		       RK_MPP_ACTIVATION_OBSERVATION_NONE &&
	       !activation->closure.observation.hw_status &&
	       !activation->closure.observation.bus_idle_status &&
	       !activation->closure.observation.bus_idle_checked &&
	       !activation->closure.observation.valid;
}

static bool
rk_mpp_activation_observation_matches(const struct rk_mpp_activation *activation)
{
	struct rk_mpp_job *job = activation->job;

	if (!activation->closure.observation.valid)
		return false;

	switch (activation->closure.observation.kind) {
	case RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED:
		return activation->transition_reason ==
			       RK_MPP_TRANSITION_START_FAILURE &&
		       !activation->closure.observation.hw_status &&
		       !activation->closure.observation.bus_idle_status &&
		       !activation->closure.observation.bus_idle_checked;
	case RK_MPP_ACTIVATION_OBSERVATION_IRQ_ACCEPTED:
		if (activation->transition_reason != RK_MPP_TRANSITION_IRQ ||
		    !activation->closure.observation.hw_status || !job)
			return false;
		if (job->client_type == RK_MPP_DEVICE_RKVDEC)
			return activation->closure.observation.bus_idle_checked ||
			       activation->closure.observation.bus_idle_status ==
				       -EOPNOTSUPP;
		return !activation->closure.observation.bus_idle_checked &&
		       !activation->closure.observation.bus_idle_status;
	case RK_MPP_ACTIVATION_OBSERVATION_CCU_DONE_ACCEPTED:
		return activation->transition_reason ==
			       RK_MPP_TRANSITION_CCU_DONE &&
		       activation->closure.observation.hw_status && job &&
		       job->client_type == RK_MPP_DEVICE_RKVDEC &&
		       (activation->closure.observation.bus_idle_checked ||
			activation->closure.observation.bus_idle_status ==
				-EOPNOTSUPP);
	default:
		return false;
	}
}

static void rk_mpp_activation_init(struct rk_mpp_job *job)
{
	struct rk_mpp_activation *activation = &job->activation_storage;

	INIT_LIST_HEAD(&job->activations);
	rk_mpp_activation_storage_init(activation, job);
	list_add_tail(&activation->job_link, &job->activations);
	WRITE_ONCE(job->current_activation, activation);
}

static bool
rk_mpp_activation_retirement_released(const struct rk_mpp_activation *activation)
{
	if (activation->slot_state == RK_MPP_ACTIVATION_UNINSTALLED)
		return activation->transition_reason == RK_MPP_TRANSITION_NONE &&
		       rk_mpp_activation_closure_pristine(activation);
	if (activation->slot_state == RK_MPP_ACTIVATION_SUPERSEDED)
		return activation->transition_reason ==
			       RK_MPP_TRANSITION_RETRY_REPLACED &&
		       activation->closure.state ==
			       RK_MPP_ACTIVATION_CLOSURE_RETIRED &&
		       rk_mpp_activation_observation_pristine(activation) &&
		       activation->closure.group.valid &&
		       !activation->closure.group.status &&
		       activation->closure.group.result.quiesced &&
		       activation->closure.core.valid;
	if (activation->slot_state != RK_MPP_ACTIVATION_RETIRED ||
	    activation->transition_reason <= RK_MPP_TRANSITION_NONE ||
	    activation->transition_reason >= RK_MPP_TRANSITION_RETRY_REPLACED ||
	    activation->closure.state != RK_MPP_ACTIVATION_CLOSURE_RETIRED)
		return false;
	if (activation->closure.observation.valid)
		return activation->closure.terminal_scope ==
			       RK_MPP_ACTIVATION_RETIREMENT_NONE &&
		       !activation->closure.group.valid &&
		       !activation->closure.core.valid &&
		       !activation->closure.terminal.valid &&
		       rk_mpp_activation_observation_matches(activation);

	return rk_mpp_activation_observation_pristine(activation) &&
	       ((activation->closure.terminal_scope ==
		 RK_MPP_ACTIVATION_RETIREMENT_CORE &&
		 activation->closure.terminal.valid &&
		 !activation->closure.terminal.status &&
		 activation->closure.terminal.result.quiesced) ||
		(activation->closure.terminal_scope ==
		 RK_MPP_ACTIVATION_RETIREMENT_CCU_GROUP &&
		 activation->closure.group.valid &&
		 !activation->closure.group.status &&
		 activation->closure.group.result.quiesced &&
		 activation->closure.core.valid));
}

static bool
rk_mpp_activation_resources_released(const struct rk_mpp_activation *activation)
{
	if (!activation ||
	    memchr_inv(&activation->resources, 0,
		       sizeof(activation->resources)))
		return false;

	return activation->resource_state ==
			RK_MPP_ACTIVATION_RESOURCES_PRISTINE ||
	       activation->resource_state ==
			RK_MPP_ACTIVATION_RESOURCES_HANDED_OFF ||
	       activation->resource_state ==
			RK_MPP_ACTIVATION_RESOURCES_DRAINED;
}

static bool
rk_mpp_activation_storage_released(const struct rk_mpp_activation *activation)
{
	return rk_mpp_activation_refs_released(activation) &&
	       !activation->selected_hw &&
	       rk_mpp_activation_retirement_released(activation) &&
	       rk_mpp_activation_resources_released(activation);
}

static bool rk_mpp_job_activation_storage_released(struct rk_mpp_job *job)
{
	struct rk_mpp_activation *activation;

	list_for_each_entry(activation, &job->activations, job_link) {
		if (!rk_mpp_activation_storage_released(activation))
			return false;
	}

	return true;
}

static bool rk_mpp_job_activation_hardware_released(struct rk_mpp_job *job)
{
	struct rk_mpp_activation *activation;

	list_for_each_entry(activation, &job->activations, job_link) {
		if (activation->selected_hw)
			return false;
	}

	return true;
}

static u64
rk_mpp_activation_install_locked(struct rk_mpp_hw *hw,
				 struct rk_mpp_activation *activation)
{
	u64 generation;

	lockdep_assert_held(&hw->lock);
	if (!activation || !activation->job ||
	    activation->selected_hw != hw ||
	    activation->slot_state != RK_MPP_ACTIVATION_UNINSTALLED ||
	    activation->resource_state !=
		    RK_MPP_ACTIVATION_RESOURCES_PRISTINE ||
	    activation->transition_reason != RK_MPP_TRANSITION_NONE ||
	    activation->generation || activation->watchdog_deadline ||
	    activation->watchdog_deadline_valid ||
	    !rk_mpp_activation_closure_pristine(activation))
		return 0;

	generation = rk_mpp_hw_advance_active_generation_locked(hw);
	activation->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	activation->resource_state = RK_MPP_ACTIVATION_RESOURCES_OWNED;
	activation->transition_reason = RK_MPP_TRANSITION_NONE;
	activation->generation = generation;
	activation->watchdog_deadline = 0;
	activation->watchdog_deadline_valid = false;

	return generation;
}

static u64 rk_mpp_hw_install_active_locked(struct rk_mpp_hw *hw,
					   struct rk_mpp_job *job)
{
	struct rk_mpp_activation *activation = job->current_activation;
	u64 generation;

	lockdep_assert_held(&hw->lock);
	if (!rk_mpp_activation_ref_empty(&hw->active_ref))
		return 0;
	if (!activation || activation->job != job)
		return 0;

	generation = rk_mpp_activation_install_locked(hw, activation);
	if (!generation)
		return 0;
	if (!rk_mpp_activation_ref_get(&hw->active_ref, activation)) {
		activation->slot_state = RK_MPP_ACTIVATION_UNINSTALLED;
		activation->resource_state =
			RK_MPP_ACTIVATION_RESOURCES_PRISTINE;
		activation->transition_reason = RK_MPP_TRANSITION_NONE;
		activation->generation = 0;
		activation->watchdog_deadline = 0;
		activation->watchdog_deadline_valid = false;
		return 0;
	}

	return generation;
}

static bool
rk_mpp_transition_yields_to_fault(enum rk_mpp_activation_transition_reason reason)
{
	return reason == RK_MPP_TRANSITION_IRQ ||
	       reason == RK_MPP_TRANSITION_CCU_DONE ||
	       reason == RK_MPP_TRANSITION_TIMEOUT;
}

static bool
rk_mpp_transition_reason_valid(enum rk_mpp_activation_transition_reason reason)
{
	return reason > RK_MPP_TRANSITION_NONE &&
	       reason < RK_MPP_TRANSITION_COUNT &&
	       reason != RK_MPP_TRANSITION_RETRY_REPLACED;
}

/*
 * Result arbitration is independent of arrival order.  A proved DMA fault or
 * watchdog expiry outranks administrative cancellation; an observed backend
 * error outranks cancellation too, while a clean IRQ/CCU completion does not.
 * Equal classes fall back to the stable reason number so A+B and B+A choose
 * exactly the same result.
 */
static unsigned int
rk_mpp_transition_priority(enum rk_mpp_activation_transition_reason reason,
			   int result)
{
	switch (reason) {
	case RK_MPP_TRANSITION_IOMMU_FAULT:
		return 900;
	case RK_MPP_TRANSITION_TIMEOUT:
		return 800;
	case RK_MPP_TRANSITION_IRQ:
	case RK_MPP_TRANSITION_CCU_DONE:
		return result ? 700 : 100;
	case RK_MPP_TRANSITION_CCU_DEPENDENT_ABORT:
		return 650;
	case RK_MPP_TRANSITION_REMOVE:
		return 600;
	case RK_MPP_TRANSITION_SHUTDOWN:
		return 590;
	case RK_MPP_TRANSITION_SESSION_CLOSE:
		return 500;
	case RK_MPP_TRANSITION_SESSION_RESET:
		return 490;
	case RK_MPP_TRANSITION_START_FAILURE:
		return 400;
	default:
		return 0;
	}
}

static bool
rk_mpp_activation_note_reason(struct rk_mpp_activation *activation,
			      enum rk_mpp_activation_transition_reason reason,
			      bool result_valid, int result)
{
	u32 bit;

	if (!activation || activation->outcome_finalized ||
	    !rk_mpp_transition_reason_valid(reason))
		return false;
	bit = BIT(reason);
	activation->reason_mask |= bit;
	if (result_valid) {
		if (activation->reason_result_mask & bit) {
			int previous = activation->reason_result[reason];

			if (!previous || (result && result < previous))
				activation->reason_result[reason] = result;
		} else {
			activation->reason_result[reason] = result;
		}
		activation->reason_result_mask |= bit;
	}

	return true;
}

static bool
rk_mpp_activation_arbitrate(struct rk_mpp_activation *activation,
			    int *final_result)
{
	enum rk_mpp_activation_transition_reason winner = RK_MPP_TRANSITION_NONE;
	unsigned int winner_priority = 0;
	unsigned int priority;
	int reason;

	if (!activation || !final_result)
		return false;
	for (reason = RK_MPP_TRANSITION_START_FAILURE;
	     reason < RK_MPP_TRANSITION_COUNT; reason++) {
		u32 bit = BIT(reason);

		if (!(activation->reason_mask & bit) ||
		    !(activation->reason_result_mask & bit) ||
		    reason == RK_MPP_TRANSITION_RETRY_REPLACED)
			continue;
		priority = rk_mpp_transition_priority(reason,
						      activation->reason_result[reason]);
		if (priority > winner_priority ||
		    (priority == winner_priority && reason > winner)) {
			winner = reason;
			winner_priority = priority;
		}
	}
	if (winner == RK_MPP_TRANSITION_NONE)
		return false;
	*final_result = activation->reason_result[winner];

	return true;
}

static struct rk_mpp_activation *
rk_mpp_hw_claim_active_locked(struct rk_mpp_hw *hw,
			      struct rk_mpp_activation *match,
			      u64 generation,
			      enum rk_mpp_activation_transition_reason reason,
			      struct rk_mpp_activation_claim_token *token)
{
	struct rk_mpp_activation *activation;

	lockdep_assert_held(&hw->lock);
	if (!token || !rk_mpp_activation_ref_empty(&token->ref) || token->reason)
		return NULL;
	if (reason <= RK_MPP_TRANSITION_NONE ||
	    reason >= RK_MPP_TRANSITION_COUNT ||
	    reason == RK_MPP_TRANSITION_RETRY_REPLACED)
		return NULL;

	activation = hw->active_ref.activation;
	if (!activation || !activation->job ||
	    activation->job->current_activation != activation ||
	    hw->active_ref.generation != activation->generation ||
	    (match && activation != match) ||
	    (generation && hw->active_ref.generation != generation) ||
	    (hw->iommu_fault_pending &&
	     rk_mpp_transition_yields_to_fault(reason)))
		return NULL;
	if (WARN_ON_ONCE(activation->slot_state !=
			 RK_MPP_ACTIVATION_SLOTTED ||
			 activation->transition_reason !=
			 RK_MPP_TRANSITION_NONE))
		return NULL;

	if (!rk_mpp_activation_ref_move(&token->ref, &hw->active_ref))
		return NULL;
	activation->slot_state = RK_MPP_ACTIVATION_CLAIMED;
	activation->transition_reason = reason;
	if (WARN_ON_ONCE(!rk_mpp_activation_note_reason(activation, reason,
							false, 0))) {
		activation->slot_state = RK_MPP_ACTIVATION_SLOTTED;
		activation->transition_reason = RK_MPP_TRANSITION_NONE;
		WARN_ON_ONCE(!rk_mpp_activation_ref_move(&hw->active_ref,
							 &token->ref));
		return NULL;
	}
	token->reason = reason;

	return activation;
}

static bool rk_mpp_hw_restore_active_locked(struct rk_mpp_hw *hw,
					    struct rk_mpp_activation_claim_token *token)
{
	struct rk_mpp_activation *activation;

	lockdep_assert_held(&hw->lock);
	if (!token || !rk_mpp_activation_ref_valid(&token->ref))
		return false;
	activation = token->ref.activation;
	if (WARN_ON_ONCE(activation &&
			 (!activation->job ||
			  activation->job->current_activation != activation ||
			  list_empty(&activation->job_link))))
		return false;

	if (!rk_mpp_activation_ref_empty(&hw->active_ref))
		return false;
	if (WARN_ON_ONCE(!activation || activation->slot_state !=
			 RK_MPP_ACTIVATION_CLAIMED ||
			 activation->transition_reason != token->reason ||
			 activation->generation != token->ref.generation ||
			 token->reason == RK_MPP_TRANSITION_NONE))
		return false;

	if (!rk_mpp_activation_ref_move(&hw->active_ref, &token->ref))
		return false;
	activation->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	activation->transition_reason = RK_MPP_TRANSITION_NONE;
	token->reason = RK_MPP_TRANSITION_NONE;

	return true;
}

struct rk_mpp_batch_state {
	struct list_head jobs;
	struct rk_mpp_job *cur_job;
	u32 req_cnt;
	bool skip_group;
	bool restart_unsafe; /* a collected command must not run twice */
};

static const struct file_operations rk_mpp_fops;
static const struct rk_mpp_backend_ops rk_mpp_rkvenc2_backend_ops;
static const struct rk_mpp_backend_ops rk_mpp_rkvdec2_backend_ops;
static const struct rk_mpp_backend_ops rk_mpp_av1_backend_ops;
static irqreturn_t rk_mpp_av1_afbc_irq(struct rk_mpp_hw *hw);
static void rk_mpp_batch_release_jobs(struct rk_mpp_batch_state *batch);
static struct rk_mpp_job *
rk_mpp_batch_get_job(struct rk_mpp_batch_state *batch,
		     struct rk_mpp_session *session);
static void rk_mpp_batch_cancel_session_jobs(struct rk_mpp_batch_state *batch,
					     struct rk_mpp_session *session);
static void rk_mpp_job_get(struct rk_mpp_job *job);
static void rk_mpp_job_put(struct rk_mpp_job *job);
static struct rk_mpp_hw *rk_mpp_job_get_hw(struct rk_mpp_job *job);
static bool
rk_mpp_activation_take_selected_hw_locked(struct rk_mpp_activation *activation,
					  struct rk_mpp_hw *expected_hw,
					  struct rk_mpp_hw **selected_hw);
static bool
rk_mpp_activation_release_selected_hw(struct rk_mpp_activation *activation);
static bool rk_mpp_dispatch_lease_released(const struct rk_mpp_job *job);
static void rk_mpp_scheduler_release_session(struct rk_mpp_job *job);
static int rk_mpp_job_queue_current_locked(struct rk_mpp_job *job);
static struct rk_mpp_job *
rk_mpp_hw_take_active_job(struct rk_mpp_hw *hw,
			  enum rk_mpp_activation_transition_reason reason,
			  u32 *irq_status,
			  struct rk_mpp_activation_claim_token *token);
static struct rk_mpp_job *
rk_mpp_hw_take_irq_job(struct rk_mpp_hw *hw, u32 *irq_status,
		       bool *fault_pending,
		       struct rk_mpp_activation_claim_token *token);
static bool rk_mpp_hw_take_active_if(struct rk_mpp_hw *hw,
				     struct rk_mpp_job *match,
				     u32 *irq_status,
				     struct rk_mpp_activation_claim_token *token);
static void rk_mpp_hw_timeout_work(struct work_struct *work);
static void rk_mpp_hw_iommu_fault_work(struct work_struct *work);
static bool rk_mpp_hw_mark_iommu_fault(struct rk_mpp_hw *hw);
static struct rk_mpp_job *
rk_mpp_hw_take_iommu_fault_job(struct rk_mpp_hw *hw, bool *consumed,
			       struct rk_mpp_activation_claim_token *token);
static void rk_mpp_hw_cancel_timeout(struct rk_mpp_hw *hw);
static void rk_mpp_hw_cancel_timeout_sync(struct rk_mpp_hw *hw);
static void rk_mpp_hw_schedule_timeout(struct rk_mpp_hw *hw);
static void rk_mpp_hw_deactivate_aux_irqs(struct rk_mpp_hw *hw);
static void rk_mpp_hw_handle_reset_failure(struct rk_mpp_hw *hw, int error);
static void
rk_mpp_reset_domain_init(struct rk_mpp_reset_domain *domain,
			 struct device_node *node);
static const struct rk_mpp_reset_backend_ops
	rk_mpp_reset_control_backend_ops;
static struct rk_mpp_reset_domain *
rk_mpp_reset_domain_get_locked(struct rk_mpp_service *srv,
			       struct device_node *node, bool *added);
static int
rk_mpp_cluster_reset_valid_locked(struct rk_mpp_reset_domain *domain,
				  const struct rk_mpp_cluster_reset_request *request);
static int
rk_mpp_reset_domain_begin(struct rk_mpp_hw *hw,
			  enum rk_mpp_reset_domain_state operation,
			  const struct rk_mpp_cluster_reset_request *request);
static void rk_mpp_reset_domain_finish(struct rk_mpp_hw *hw, int error);
static int
rk_mpp_reset_domain_register_member(struct rk_mpp_reset_domain *domain,
				    struct rk_mpp_hw *hw);
static int rk_mpp_reset_domain_unregister_member(struct rk_mpp_hw *hw);
static bool rk_mpp_hw_terminal_drain_power(struct rk_mpp_hw *hw);
static int rk_mpp_hw_terminal_isolate(struct rk_mpp_hw *hw);
static void
rk_mpp_recovery_result_init(struct rk_mpp_cluster_recovery_result *result);
static int
rk_mpp_cluster_collect_dma(const struct rk_mpp_cluster_reset_request *request,
			   struct rk_mpp_cluster_dma_set *set);
static int
rk_mpp_cluster_refresh_dma(const struct rk_mpp_cluster_reset_request *request,
			   const struct rk_mpp_cluster_dma_set *set,
			   struct rk_mpp_cluster_recovery_result *result,
			   struct rk_mpp_hw **failed_hw);
static u32
rk_mpp_cluster_isolated_dma_count(const struct rk_mpp_cluster_dma_set *set);
static int
rk_mpp_hw_stop_and_recover(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
			   struct rk_mpp_cluster_recovery_result *result);
static u32 rk_mpp_rkvdec2_stop_command(u32 core_work);
static int
rk_mpp_rkvdec2_force_stop_ccu(struct rk_mpp_hw *ccu,
			      struct rk_mpp_cluster_recovery_result *result);
static int
rk_mpp_cluster_reset_group(struct rk_mpp_cluster_reset_request *request,
			   struct rk_mpp_cluster_reset_result *result);
static int
rk_mpp_rkvdec2_restart_ccu_unfinished_jobs(struct rk_mpp_hw *ccu,
					   const struct rk_mpp_cluster_recovery_result *group);
static u32 rk_mpp_rkvdec2_drain_ccu_done_jobs(struct rk_mpp_hw *ccu);
static int rk_mpp_rkvdec2_wait_bus_idle(struct rk_mpp_hw *hw,
					bool *checked);
static int
rk_mpp_rkvdec2_reset_soft_ccu_job(struct rk_mpp_job *job,
				  struct rk_mpp_cluster_recovery_result *result);
static int rk_mpp_rkvdec2_publish_and_start_core(struct rk_mpp_job *job,
						 u64 generation,
						 u32 start_value);
static int
rk_mpp_hw_abort_ccu_dependents(struct rk_mpp_hw *ccu,
			       const struct rk_mpp_cluster_recovery_result *group,
			       int result,
			       enum rk_mpp_activation_transition_reason reason);
static int rk_mpp_hw_shutdown_hard_ccu(struct rk_mpp_hw *hw);
static void
rk_mpp_hw_abort_ccu_active_dependents(struct rk_mpp_hw *ccu,
				      struct rk_mpp_hw *skip, int result,
				      const struct rk_mpp_cluster_recovery_result *group);
static bool rk_mpp_job_rkvenc_slice_mode(struct rk_mpp_job *job);
static void rk_mpp_job_rkvenc_fixup_slice_flush(struct rk_mpp_job *job);
static bool rk_mpp_job_rkvenc_slice_ready(struct rk_mpp_job *job);
static bool rk_mpp_job_rkvenc_slice_done(struct rk_mpp_job *job);
static void rk_mpp_job_push_rkvenc_slice(struct rk_mpp_job *job, u32 value);
static int rk_mpp_job_pop_rkvenc_slice(struct rk_mpp_job *job, u32 *value);
static int rk_mpp_job_apply_rcb_info(struct rk_mpp_job *job);
static void rk_mpp_rkvdec2_prepare_ccu_regs(struct rk_mpp_job *job);
static void rk_mpp_scheduler_work(struct work_struct *work);
static void
rk_mpp_session_abort_jobs(struct rk_mpp_session *session,
			  enum rk_mpp_activation_transition_reason reason);
static int rk_mpp_session_poll_job(struct rk_mpp_session *session, u32 flags);
static void rk_mpp_session_poll_notify(struct rk_mpp_session *session);
static int rk_mpp_session_poll_irq(struct rk_mpp_session *session,
				   const struct mpp_request *req,
				   u32 flags);
static int rk_mpp_process_request(struct rk_mpp_session *session,
				  struct mpp_request *req,
				  struct rk_mpp_batch_state *batch);
static int rk_mpp_release(struct inode *inode, struct file *filp);
static struct rk_mpp_hw *
rk_mpp_iommu_find_fault_hw(struct list_head *fault_hws,
			   struct iommu_domain *domain,
			   struct device *iommu_dev);
static struct rk_mpp_hw *
rk_mpp_hard_fault_owner(struct list_head *fault_hws,
			struct rk_mpp_hw *source, u32 descriptor_iova,
			bool descriptor_valid);
static bool rk_mpp_hard_fault_descriptor_iova(struct rk_mpp_hw *hw,
					      u32 *descriptor_iova);
static struct rk_mpp_service rk_mpp_srv;
static struct rk_mpp_debug_event
	rk_mpp_debug_events[RK_MPP_DEBUG_EVENT_COUNT];
static bool rk_mpp_runtime_registered;
static void rk_mpp_runtime_unregister(void);

static void rk_mpp_service_state_init(struct rk_mpp_service *srv)
{
	memset(srv, 0, sizeof(*srv));
	mutex_init(&srv->hw_lock);
	mutex_init(&srv->dma_group_lock);
	mutex_init(&srv->sched_lock);
	mutex_init(&srv->quarantine_lock);
	mutex_init(&srv->rkvenc_dchs_lifecycle_lock);
	spin_lock_init(&srv->fault_lock);
	spin_lock_init(&srv->rkvenc_dchs_lock);
	raw_spin_lock_init(&srv->debug_lock);
	if (srv == &rk_mpp_srv) {
		memset(rk_mpp_debug_events, 0, sizeof(rk_mpp_debug_events));
		srv->debug_events = rk_mpp_debug_events;
	}
	WRITE_ONCE(srv->debug_ready, true);
	INIT_LIST_HEAD(&srv->hw_list);
	INIT_LIST_HEAD(&srv->dma_groups);
	INIT_LIST_HEAD(&srv->fault_hws);
	INIT_LIST_HEAD(&srv->queued_jobs);
	INIT_LIST_HEAD(&srv->quarantined_activations);
	INIT_WORK(&srv->sched_work, rk_mpp_scheduler_work);
}

/*
 * Coordinator (CCU) devices are rk_mpp_hw instances whose run_lock and lock
 * nest inside their cores' same-named locks. Distinct lockdep classes let
 * the core -> coordinator ordering be validated instead of reported as
 * same-class recursion, which would also disable lockdep for the boot.
 */
static struct lock_class_key rk_mpp_ccu_run_lock_key;
static struct lock_class_key rk_mpp_ccu_hw_lock_key;

/*
 * Every lock, list, completion, reference and work item of a hardware object
 * that does not depend on the device behind it.  Probe and the KUnit fixtures
 * both come through here, so a new member initialised in this function is
 * initialised in every fixture as well.
 */
static void rk_mpp_hw_state_init(struct rk_mpp_hw *hw, bool coordinator)
{
	refcount_set(&hw->refs, 1);
	init_completion(&hw->released);
	mutex_init(&hw->run_lock);
	mutex_init(&hw->ccu_recovery_lock);
	spin_lock_init(&hw->lock);
	raw_spin_lock_init(&hw->aux_lock);
	raw_spin_lock_init(&hw->regs_lock);
	if (coordinator) {
		lockdep_set_class(&hw->run_lock, &rk_mpp_ccu_run_lock_key);
		lockdep_set_class(&hw->lock, &rk_mpp_ccu_hw_lock_key);
	}
	atomic_set(&hw->irq_disable_depth, 0);
	atomic_set(&hw->power_count, 0);
	INIT_LIST_HEAD(&hw->fault_link);
	INIT_LIST_HEAD(&hw->reset_domain_link);
	INIT_LIST_HEAD(&hw->cluster_link);
	INIT_LIST_HEAD(&hw->rkvdec_ccu_jobs);
	INIT_DELAYED_WORK(&hw->timeout_work, rk_mpp_hw_timeout_work);
	INIT_WORK(&hw->iommu_fault_work, rk_mpp_hw_iommu_fault_work);
}

static const char *rk_mpp_debug_event_name(enum rk_mpp_debug_event_type type)
{
	switch (type) {
	case RK_MPP_DEBUG_REQUEST_FAIL:
		return "request-fail";
	case RK_MPP_DEBUG_SELECT_FAIL:
		return "select-fail";
	case RK_MPP_DEBUG_TRANSLATE_FAIL:
		return "translate-fail";
	case RK_MPP_DEBUG_RCB_FAIL:
		return "rcb-fail";
	case RK_MPP_DEBUG_SUBMIT_FAIL:
		return "submit-fail";
	case RK_MPP_DEBUG_POLL_FAIL:
		return "poll-fail";
	case RK_MPP_DEBUG_QUEUED:
		return "queued";
	case RK_MPP_DEBUG_DISPATCH:
		return "dispatch";
	case RK_MPP_DEBUG_STARTED:
		return "started";
	case RK_MPP_DEBUG_IRQ:
		return "irq";
	case RK_MPP_DEBUG_DONE:
		return "done";
	case RK_MPP_DEBUG_TIMEOUT:
		return "timeout";
	case RK_MPP_DEBUG_IOMMU_FAULT:
		return "iommu-fault";
	case RK_MPP_DEBUG_ABORT:
		return "abort";
	case RK_MPP_DEBUG_SPURIOUS_IRQ:
		return "spurious-irq";
	default:
		return "unknown";
	}
}

static u32 rk_mpp_debug_event_trace_bit(enum rk_mpp_debug_event_type type)
{
	switch (type) {
	case RK_MPP_DEBUG_QUEUED:
	case RK_MPP_DEBUG_DISPATCH:
	case RK_MPP_DEBUG_STARTED:
	case RK_MPP_DEBUG_DONE:
		return RK_MPP_DEBUG_TRACE_LIFECYCLE;
	case RK_MPP_DEBUG_IRQ:
	case RK_MPP_DEBUG_SPURIOUS_IRQ:
		/*
		 * A spurious interrupt is interrupt activity, not a job error.
		 * Tracing interrupts without it hides the pathology the IRQ
		 * trace bit exists to find.
		 */
		return RK_MPP_DEBUG_TRACE_IRQ;
	default:
		return RK_MPP_DEBUG_TRACE_ERROR;
	}
}

static void rk_mpp_debug_ring_push(struct rk_mpp_service *srv,
				   struct rk_mpp_debug_event *event)
{
	unsigned long flags;

	if (WARN_ON_ONCE(!srv->debug_events))
		return;

	raw_spin_lock_irqsave(&srv->debug_lock, flags);
	event->seq = ++srv->debug_event_next_seq;
	srv->debug_events[srv->debug_event_head] = *event;
	srv->debug_event_head = (srv->debug_event_head + 1) %
				RK_MPP_DEBUG_EVENT_COUNT;
	if (srv->debug_event_count < RK_MPP_DEBUG_EVENT_COUNT)
		srv->debug_event_count++;
	raw_spin_unlock_irqrestore(&srv->debug_lock, flags);
}

static void
rk_mpp_debug_record_values(struct rk_mpp_service *srv, struct rk_mpp_hw *hw,
			   enum rk_mpp_debug_event_type type,
			   u32 session_id, u32 job_id, u32 client_type,
			   int result, u32 irq_status, u64 data)
{
	struct rk_mpp_debug_event event = {
		.timestamp_ns = ktime_get_mono_fast_ns(),
		.data = data,
		.session_id = session_id,
		.job_id = job_id,
		.client_type = client_type,
		.irq_status = irq_status,
		.core_id = hw ? hw->core_id : -1,
		.result = result,
		.type = type,
	};

	if (!srv || !READ_ONCE(srv->debug_ready))
		return;

	if (hw) {
		/*
		 * A debug event must not fault on a core that is still being
		 * set up: it may have no match data, no device, or a device
		 * whose name is not set yet.
		 */
		const char *name = hw->dev ? dev_name(hw->dev) : NULL;

		strscpy(event.hw_name, hw->match && hw->match->name ?
			hw->match->name : "none", sizeof(event.hw_name));
		strscpy(event.dev_name, name ?: "none",
			sizeof(event.dev_name));
	} else {
		strscpy(event.hw_name, "none", sizeof(event.hw_name));
		strscpy(event.dev_name, "none", sizeof(event.dev_name));
	}

	rk_mpp_debug_ring_push(srv, &event);

	if (READ_ONCE(srv->debug_trace_mask) &
	    rk_mpp_debug_event_trace_bit(type))
		pr_info("event=%s dev=%s hw=%s core=%d session=%u job=%u client=%u result=%d irq=%#x data=%#llx\n",
			rk_mpp_debug_event_name(type), event.dev_name,
			event.hw_name, event.core_id, event.session_id,
			event.job_id, event.client_type, event.result,
			event.irq_status, event.data);
}

static void rk_mpp_debug_record_job(struct rk_mpp_job *job,
				    enum rk_mpp_debug_event_type type,
				    int result, u32 irq_status, u64 data)
{
	struct rk_mpp_session *session;

	if (!job || !job->session)
		return;
	session = job->session;
	/* A completion elsewhere may drop the job's core; it needs this lock. */
	mutex_lock(&session->lock);
	rk_mpp_debug_record_values(session->srv,
				   job->current_activation->selected_hw, type,
				   session->id, job->id, job->client_type,
				   result, irq_status, data);
	mutex_unlock(&session->lock);
}

static void rk_mpp_debug_record_active(struct rk_mpp_hw *hw,
				       enum rk_mpp_debug_event_type type,
				       int result, u32 irq_status, u64 data)
{
	struct rk_mpp_job *job;
	unsigned long flags;
	u32 session_id = 0;
	u32 job_id = 0;
	u32 client_type = RK_MPP_DEVICE_BUTT;

	spin_lock_irqsave(&hw->lock, flags);
	job = rk_mpp_hw_active_job_locked(hw);
	if (job) {
		session_id = job->session->id;
		job_id = job->id;
		client_type = job->client_type;
	}
	spin_unlock_irqrestore(&hw->lock, flags);

	rk_mpp_debug_record_values(hw->srv, hw, type, session_id, job_id,
				   client_type, result, irq_status, data);
}

static int rk_mpp_debug_client_index(enum rk_mpp_device_type type)
{
	switch (type) {
	case RK_MPP_DEVICE_AV1DEC:
		return RK_MPP_DEBUG_CLIENT_AV1;
	case RK_MPP_DEVICE_RKVDEC:
		return RK_MPP_DEBUG_CLIENT_RKVDEC;
	case RK_MPP_DEVICE_RKVENC:
		return RK_MPP_DEBUG_CLIENT_RKVENC;
	default:
		return -EINVAL;
	}
}

static int rk_mpp_core_counter_index(const struct rk_mpp_hw *hw)
{
	if (!hw || !hw->match || !hw->match->contributes_support)
		return -EINVAL;
	if (rk_mpp_debug_client_index(hw->match->type) < 0)
		return -EINVAL;
	if (hw->core_id < 0 || hw->core_id >= RK_MPP_CORE_COUNTER_COUNT)
		return -EINVAL;

	return hw->core_id;
}

static void
rk_mpp_count_core(atomic_t counters[RK_MPP_DEBUG_CLIENT_COUNT]
				   [RK_MPP_CORE_COUNTER_COUNT],
		  const struct rk_mpp_hw *hw)
{
	int client = hw && hw->match ?
		     rk_mpp_debug_client_index(hw->match->type) : -EINVAL;
	int index = rk_mpp_core_counter_index(hw);

	if (client < 0 || index < 0)
		return;

	atomic_inc(&counters[client][index]);
}

static void rk_mpp_atomic64_max(atomic64_t *counter, u64 value)
{
	s64 old = atomic64_read(counter);

	while ((u64)old < value) {
		s64 prev = atomic64_cmpxchg(counter, old, value);

		if (prev == old)
			break;
		old = prev;
	}
}

static int rk_mpp_debugfs_atomic64_get(void *data, u64 *val)
{
	*val = atomic64_read(data);
	return 0;
}

DEFINE_DEBUGFS_ATTRIBUTE(rk_mpp_debugfs_atomic64_fops,
			 rk_mpp_debugfs_atomic64_get, NULL, "%llu\n");

static void rk_mpp_debugfs_create_atomic64(const char *name, atomic64_t *value)
{
	debugfs_create_file(name, 0444, rk_mpp_srv.debugfs_root, value,
			    &rk_mpp_debugfs_atomic64_fops);
}

static void
rk_mpp_count_core_ns(atomic64_t counters[RK_MPP_DEBUG_CLIENT_COUNT]
					[RK_MPP_CORE_COUNTER_COUNT],
		     const struct rk_mpp_hw *hw, u64 value, bool max)
{
	int client = hw && hw->match ?
		     rk_mpp_debug_client_index(hw->match->type) : -EINVAL;
	int index = rk_mpp_core_counter_index(hw);
	atomic64_t *counter;

	if (client < 0 || index < 0)
		return;

	counter = &counters[client][index];

	if (max)
		rk_mpp_atomic64_max(counter, value);
	else
		atomic64_add(value, counter);
}

static void rk_mpp_job_note_hw_done(struct rk_mpp_job *job)
{
	u64 elapsed;
	u64 start = rk_mpp_job_resources(job)->hw_start_ns;

	if (!start)
		return;

	elapsed = ktime_get_ns() - start;
	rk_mpp_job_resources(job)->hw_elapsed_ns += elapsed;
	rk_mpp_job_resources(job)->hw_start_ns = 0;
	rk_mpp_count_core_ns(job->session->srv->hw_total_core_ns,
			     job->current_activation->selected_hw,
			     elapsed, false);
	rk_mpp_count_core_ns(job->session->srv->hw_max_core_ns,
			     job->current_activation->selected_hw,
			     elapsed, true);
}

static void rk_mpp_job_record_hw_stats(struct rk_mpp_job *job)
{
	u64 elapsed = rk_mpp_job_resources(job)->hw_elapsed_ns;

	if (!elapsed)
		return;

	atomic64_add(elapsed, &job->session->srv->hw_total_ns);
	rk_mpp_atomic64_max(&job->session->srv->hw_max_ns, elapsed);
	rk_mpp_job_resources(job)->hw_elapsed_ns = 0;
}

static void rk_mpp_count_scheduled_core(struct rk_mpp_job *job)
{
	struct rk_mpp_service *srv = job->session->srv;

	atomic_inc(&srv->scheduled_job_count);
	rk_mpp_count_core(srv->scheduled_core_count, job->current_activation->selected_hw);
}

static void rk_mpp_count_dispatched_core(struct rk_mpp_job *job)
{
	struct rk_mpp_service *srv = job->session->srv;

	atomic_inc(&srv->dispatched_job_count);
	rk_mpp_count_core(srv->dispatched_core_count, job->current_activation->selected_hw);
}

static void rk_mpp_count_started_core(struct rk_mpp_job *job)
{
	struct rk_mpp_service *srv = job->session->srv;

	rk_mpp_job_note_hw_done(job);
	rk_mpp_job_resources(job)->hw_start_ns = ktime_get_ns();
	atomic_inc(&srv->started_job_count);
	rk_mpp_count_core(srv->started_core_count, job->current_activation->selected_hw);
	rk_mpp_debug_record_job(job, RK_MPP_DEBUG_STARTED, 0, 0,
				job->reg_builder.image.reg_words);
}

static const struct rk_mpp_reg_layout rk_mpp_rkvenc2_reg_layout = {
	.region_count = 1,
	.regions = {
		{
			.abi_offset = 0,
			.size = RK_MPP_RKVENC2_MIN_REG_SIZE,
		},
	},
};

static const struct rk_mpp_reg_layout rk_mpp_rkvdec2_reg_layout = {
	.region_count = 1,
	.regions = {
		{
			.abi_offset = 0,
			.size = RK_MPP_RKVDEC2_MIN_REG_SIZE,
		},
	},
};

static const struct rk_mpp_reg_layout rk_mpp_av1_reg_layout = {
	.region_count = 3,
	.regions = {
		{
			.abi_offset = RK_MPP_AV1_VCD_ABI_OFFSET,
			.size = RK_MPP_AV1_VCD_MIN_REG_SIZE,
		},
		{
			.abi_offset = RK_MPP_AV1_CACHE_ABI_OFFSET,
			.size = RK_MPP_AV1_CACHE_MIN_REG_SIZE,
		},
		{
			.abi_offset = RK_MPP_AV1_AFBC_ABI_OFFSET,
			.size = RK_MPP_AV1_AFBC_MIN_REG_SIZE,
		},
	},
};

static const struct rk_mpp_aux_irq_desc rk_mpp_av1_aux_irqs[] = {
	{
		.name = "av1dec-afbc",
		.index = 2,
		.handler = rk_mpp_av1_afbc_irq,
	},
};

static const struct rk_mpp_reg_layout *
rk_mpp_reg_layout_for_type(u32 client_type)
{
	switch (client_type) {
	case RK_MPP_DEVICE_AV1DEC:
		return &rk_mpp_av1_reg_layout;
	case RK_MPP_DEVICE_RKVDEC:
		return &rk_mpp_rkvdec2_reg_layout;
	case RK_MPP_DEVICE_RKVENC:
		return &rk_mpp_rkvenc2_reg_layout;
	default:
		return NULL;
	}
}

static int
rk_mpp_reg_region_for_span(const struct rk_mpp_reg_layout *layout,
			   u32 offset, u32 size, u32 *region_index,
			   u32 *region_offset)
{
	u32 end;
	u32 i;

	if (!layout || !size || offset % sizeof(u32) ||
	    size % sizeof(u32))
		return -EINVAL;
	if (check_add_overflow(offset, size, &end))
		return -EOVERFLOW;

	for (i = 0; i < layout->region_count; i++) {
		const struct rk_mpp_reg_region_desc *region =
			&layout->regions[i];
		u32 region_end;

		if (check_add_overflow(region->abi_offset, region->size,
				       &region_end))
			return -EOVERFLOW;
		if (offset < region->abi_offset || end > region_end)
			continue;

		if (region_index)
			*region_index = i;
		if (region_offset)
			*region_offset = offset - region->abi_offset;
		return 0;
	}

	return -ERANGE;
}

static const struct rk_mpp_hw_match rk_mpp_rkvenc2_core = {
	.name = "rkvenc2",
	.alias = "rkvenc",
	.ccu_compatible = "rockchip,rkv-encoder-v2-ccu",
	.type = RK_MPP_DEVICE_RKVENC,
	.contributes_support = true,
	.requires_clocks = true,
	.min_reg_size = RK_MPP_RKVENC2_MIN_REG_SIZE,
	.reg_layout = &rk_mpp_rkvenc2_reg_layout,
	.expected_hw_id = RK_MPP_RKVENC2_HW_ID,
	.ops = &rk_mpp_rkvenc2_backend_ops,
};

static const struct rk_mpp_hw_match rk_mpp_rkvdec2_core = {
	.name = "rkvdec2",
	.alias = "rkvdec",
	.ccu_compatible = "rockchip,rkv-decoder-v2-ccu",
	.type = RK_MPP_DEVICE_RKVDEC,
	.contributes_support = true,
	.requires_clocks = true,
	.requires_core_mask = true,
	.min_reg_size = RK_MPP_RKVDEC2_MIN_REG_SIZE,
	.reg_layout = &rk_mpp_rkvdec2_reg_layout,
	.expected_hw_id = RK_MPP_RKVDEC2_HW_ID,
	.ops = &rk_mpp_rkvdec2_backend_ops,
};

static const struct rk_mpp_hw_match rk_mpp_av1_core = {
	.name = "av1dec",
	.alias = "av1dec",
	.type = RK_MPP_DEVICE_AV1DEC,
	.contributes_support = true,
	.requires_clocks = true,
	.reset_requires_terminal_isolation = true,
	.min_reg_size = RK_MPP_AV1_VCD_MIN_REG_SIZE,
	.reg_layout = &rk_mpp_av1_reg_layout,
	.aux_irqs = rk_mpp_av1_aux_irqs,
	.aux_irq_count = ARRAY_SIZE(rk_mpp_av1_aux_irqs),
	.expected_hw_id = RK_MPP_AV1_HW_ID,
	.ops = &rk_mpp_av1_backend_ops,
};

static const struct rk_mpp_hw_match rk_mpp_rkvenc2_ccu = {
	.name = "rkvenc2-ccu",
	.type = RK_MPP_DEVICE_BUTT,
};

static const struct rk_mpp_hw_match rk_mpp_rkvdec2_ccu = {
	.name = "rkvdec2-ccu",
	.type = RK_MPP_DEVICE_BUTT,
	.requires_clocks = true,
	.min_reg_size = RK_MPP_RKVDEC2_CCU_MIN_REG_SIZE,
};

static const struct of_device_id rk_mpp_hw_of_match[] = {
	{ .compatible = "rockchip,rkv-encoder-v2-core", .data = &rk_mpp_rkvenc2_core },
	{ .compatible = "rockchip,rkv-decoder-v2", .data = &rk_mpp_rkvdec2_core },
	{ .compatible = "rockchip,av1-decoder", .data = &rk_mpp_av1_core },
	{ .compatible = "rockchip,rkv-encoder-v2-ccu", .data = &rk_mpp_rkvenc2_ccu },
	{ .compatible = "rockchip,rkv-decoder-v2-ccu", .data = &rk_mpp_rkvdec2_ccu },
	{ }
};
MODULE_DEVICE_TABLE(of, rk_mpp_hw_of_match);

#define RK_MPP_RKVDEC_REG_FMT			9
#define RK_MPP_RKVDEC_EN_MODE_WORD		13
#define RK_MPP_RKVDEC_CORE_CTRL_WORD		28
#define RK_MPP_RKVDEC_TIMEOUT_THRESHOLD_WORD	32
#define RK_MPP_RKVDEC_FILM_IDX_MASK		GENMASK(25, 16)
#define RK_MPP_RKVDEC_FILM_IDX_SHIFT		16
#define RK_MPP_RKVDEC_CCU_TIMEOUT_DISABLE	BIT(1)
#define RK_MPP_RKVENC_PIC_BASE_WORDS		(0x0280 / sizeof(u32))
#define RK_MPP_RKVENC_OSD_BASE_WORDS		(0x3000 / sizeof(u32))
#define RK_MPP_RKVENC_SRC0_WORD			RK_MPP_RKVENC_PIC_BASE_WORDS
#define RK_MPP_RKVENC_SRC2_WORD			(RK_MPP_RKVENC_PIC_BASE_WORDS + 2)
#define RK_MPP_RKVENC_ENC_PIC_WORD		(RK_MPP_RKVENC_PIC_BASE_WORDS + 32)
#define RK_MPP_RKVENC_SLI_SPLIT_WORD		(RK_MPP_RKVENC_PIC_BASE_WORDS + 56)
/* 0x02d8: external line buffer top address (VEPU580 ebuft_addr). */
#define RK_MPP_RKVENC_EXT_LINE_BUF_WORD	(RK_MPP_RKVENC_PIC_BASE_WORDS + 22)
#define RK_MPP_RKVENC_FMT_WORD			(0x0300 / sizeof(u32))
#define RK_MPP_RKVENC_FMT_MASK			0x1
#define RK_MPP_RKVENC_DCHS_WORD		(0x0304 / sizeof(u32))
#define RK_MPP_RKVENC_START_BASE		0x0010
#define RK_MPP_RKVENC_CLR_BASE			0x0014
#define RK_MPP_RKVENC_INT_MASK_BASE		0x0024
#define RK_MPP_RKVENC_INT_CLR_BASE		0x0028
#define RK_MPP_RKVENC_INT_STA_BASE		0x002c
#define RK_MPP_RKVENC_WATCHDOG_BASE		0x0038
#define RK_MPP_RKVENC_RESOLUTION_BASE		0x0310
#define RK_MPP_RKVENC_COUNTER_CLR_BASE		0x5300
#define RK_MPP_RKVENC_BS_TOP_BASE		0x02b0
#define RK_MPP_RKVENC_BS_TOP_WORD		(RK_MPP_RKVENC_BS_TOP_BASE / sizeof(u32))
#define RK_MPP_RKVENC_BS_BOTTOM_BASE		0x02b4
#define RK_MPP_RKVENC_BS_READ_BASE		0x02b8
#define RK_MPP_RKVENC_BS_WRITE_BASE		0x02bc
#define RK_MPP_RKVENC_BS_STATE_BASE		0x402c
#define RK_MPP_RKVENC_SLICE_NUM_BASE		0x4034
#define RK_MPP_RKVENC_SLICE_LEN_BASE		0x4038
#define RK_MPP_RKVENC_INT_DONE			BIT(0)
#define RK_MPP_RKVENC_INT_SLICE_DONE		BIT(3)
#define RK_MPP_RKVENC_INT_BS_OVERFLOW		BIT(4)
#define RK_MPP_RKVENC_INT_ERROR			(BIT(5) | BIT(6) | BIT(7) | BIT(8))
#define RK_MPP_RKVENC_INT_WATCHDOG		BIT(8)
/* The frame is over, one way or the other: no further slice will come. */
#define RK_MPP_RKVENC_INT_END			(RK_MPP_RKVENC_INT_DONE | \
						 RK_MPP_RKVENC_INT_ERROR)
#define RK_MPP_RKVENC_RESET_MASK		0x03f0
#define RK_MPP_RKVENC_ENC_PIC_SLEN_FIFO	BIT(30)
#define RK_MPP_RKVENC_ENC_PIC_STND		BIT(0)	/* 0 = H.264, 1 = H.265 */
#define RK_MPP_RKVENC_SLI_SPLIT_EN		BIT(0)
#define RK_MPP_RKVENC_SLI_SPLIT_FLUSH		BIT(15)
#define RK_MPP_RKVENC_SLICE_NUM_MASK		GENMASK(5, 0)
#define RK_MPP_RKVENC_SLICE_LAST		BIT(31)
#define RK_MPP_RKVENC_DCHS_TXID_MASK		GENMASK(1, 0)
#define RK_MPP_RKVENC_DCHS_RXID_MASK		GENMASK(3, 2)
#define RK_MPP_RKVENC_DCHS_TXID_SHIFT		0
#define RK_MPP_RKVENC_DCHS_RXID_SHIFT		2
#define RK_MPP_RKVENC_DCHS_TXE			BIT(4)
#define RK_MPP_RKVENC_DCHS_RXE			BIT(5)
#define RK_MPP_RKVENC_RESOLUTION_WIDTH8_MASK	GENMASK(10, 0)
#define RK_MPP_RKVENC_RESOLUTION_HEIGHT8_MASK	GENMASK(26, 16)
#define RK_MPP_RKVENC_WATCHDOG_SUBMODULE_MASK	GENMASK(31, 24)
#define RK_MPP_RKVENC_WATCHDOG_FRAME_MASK	GENMASK(23, 0)
#define RK_MPP_RKVENC_WATCHDOG_SCALE_HZ		256000
#define RK_MPP_RKVENC_WATCHDOG_MAX_TIMEOUT_MS	800

struct rk_mpp_rkvenc_timeout_entry {
	u32 pixels;
	u32 timeout_ms;
};

static const struct rk_mpp_rkvenc_timeout_entry
rk_mpp_rkvenc_timeout_table[] = {
	{ 1920 * 1088, 50 },
	{ 2560 * 1440, 100 },
	{ 4096 * 2304, 200 },
	{ 8192 * 8192, 400 },
	{ 15360 * 8640, RK_MPP_RKVENC_WATCHDOG_MAX_TIMEOUT_MS },
};

struct rk_mpp_rkvenc_poll_slice_cfg {
	s32 poll_type;
	s32 poll_ret;
	s32 count_max;
	s32 count_ret;
};

#define RK_MPP_RKVDEC_START_BASE		0x0028
#define RK_MPP_RKVDEC_START_EN			BIT(0)
#define RK_MPP_RKVDEC_RLC_BASE			0x0200
#define RK_MPP_RKVDEC_RLC_WORD			(RK_MPP_RKVDEC_RLC_BASE / sizeof(u32))
#define RK_MPP_RKVDEC_INT_STA_BASE		0x0380
#define RK_MPP_RKVDEC_INT_STA_WORD		(RK_MPP_RKVDEC_INT_STA_BASE / sizeof(u32))
#define RK_MPP_RKVDEC_LINK_STATUS_WORD		RK_MPP_RKVDEC_INT_STA_WORD
#define RK_MPP_RKVDEC_IRQ_RAW			BIT(1)
#define RK_MPP_RKVDEC_PERF_SEL_OFFSET		0x20000
#define RK_MPP_RKVDEC_PERF_SEL_BASE		0x0424
#define RK_MPP_RKVDEC_SEL_VAL0_BASE		0x0428
#define RK_MPP_RKVDEC_SEL_VAL1_BASE		0x042c
#define RK_MPP_RKVDEC_SEL_VAL2_BASE		0x0430
#define RK_MPP_RKVDEC_SET_PERF_SEL(a, b, c)	((a) | ((b) << 8) | ((c) << 16))
#define RK_MPP_RKVDEC_1080P_PIXELS		(1920 * 1080)
#define RK_MPP_RKVDEC_4K_PIXELS		(4096 * 2304)
#define RK_MPP_RKVDEC_CCU_TIMEOUT_20MS		0x00efffff
#define RK_MPP_RKVDEC_CCU_TIMEOUT_50MS		0x02cfffff
#define RK_MPP_RKVDEC_CCU_TIMEOUT_100MS		0x04ffffff
#define RK_MPP_RKVDEC_MAX_READS_BASE		0x0518
#define RK_MPP_RKVDEC_MAX_READS			0x1c
#define RK_MPP_RKVDEC_CACHE0_SIZE_BASE		0x051c
#define RK_MPP_RKVDEC_CACHE1_SIZE_BASE		0x055c
#define RK_MPP_RKVDEC_CACHE2_SIZE_BASE		0x059c
#define RK_MPP_RKVDEC_CLR_CACHE0_BASE		0x0510
#define RK_MPP_RKVDEC_CLR_CACHE1_BASE		0x0550
#define RK_MPP_RKVDEC_CLR_CACHE2_BASE		0x0590
#define RK_MPP_RKVDEC_CACHE_CFG			(BIT(0) | BIT(1) | BIT(4))
#define RK_MPP_RKVDEC_CCU_CTRL_BASE		0x0000
#define RK_MPP_RKVDEC_CCU_AUTOGATE		BIT(0)
#define RK_MPP_RKVDEC_CCU_CFG_ADDR_BASE		0x0004
#define RK_MPP_RKVDEC_CCU_LINK_MODE_BASE	0x0008
#define RK_MPP_RKVDEC_CCU_ADD_MODE		BIT(31)
#define RK_MPP_RKVDEC_CCU_CFG_DONE_BASE		0x000c
#define RK_MPP_RKVDEC_CCU_CFG_DONE		BIT(0)
#define RK_MPP_RKVDEC_CCU_WORK_BASE		0x0018
#define RK_MPP_RKVDEC_CCU_WORK_EN		BIT(0)
#define RK_MPP_RKVDEC_CCU_WORK_MODE_BASE	0x0040
#define RK_MPP_RKVDEC_CCU_WORK_MODE		BIT(0)
#define RK_MPP_RKVDEC_CCU_CORE_WORK_BASE	0x0044
#define RK_MPP_RKVDEC_CCU_CORE_STA_BASE		0x0048
#define RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE	0x004c
#define RK_MPP_RKVDEC_CCU_CORE_ERR_BASE		0x0054
#define RK_MPP_RKVDEC_CCU_CORE_LOW_MASK		GENMASK(1, 0)
#define RK_MPP_RKVDEC_CCU_CORE_RW_MASK		GENMASK(17, 16)
#define RK_MPP_RKVDEC_DEBUG_INT_BASE		0x0440
#define RK_MPP_RKVDEC_DEBUG_BUS_IDLE		BIT(0)

static_assert(RK_MPP_RKVENC2_MIN_REG_SIZE >=
	      RK_MPP_RKVENC_COUNTER_CLR_BASE + sizeof(u32));
static_assert(RK_MPP_RKVDEC2_MIN_REG_SIZE >=
	      RK_MPP_RKVDEC_CACHE2_SIZE_BASE + sizeof(u32));
static_assert(RK_MPP_RKVDEC2_CCU_MIN_REG_SIZE >=
	      RK_MPP_RKVDEC_CCU_CORE_ERR_BASE + sizeof(u32));

enum rk_mpp_rkvdec_fmt {
	RK_MPP_RKVDEC_FMT_H265D	= 0,
	RK_MPP_RKVDEC_FMT_H264D	= 1,
	RK_MPP_RKVDEC_FMT_VP9D	= 2,
	RK_MPP_RKVDEC_FMT_AVS2	= 3,
};

enum rk_mpp_rkvenc_fmt {
	RK_MPP_RKVENC_FMT_H264E	= 0,
	RK_MPP_RKVENC_FMT_H265E	= 1,
};

/*
 * Per-codec register indices that carry a buffer address and therefore need fd
 * to IOVA translation. These are a property of the VDPU381 register file, not
 * a design choice: the sets match the vendor driver's trans_tbl_* tables in
 * mpp_rkvdec2.c element for element, because any driver that translated a
 * different set would program the hardware wrongly. The format selector that
 * chooses between them is RK_MPP_RKVDEC_REG_FMT.
 */
static const u16 rk_mpp_rkvdec_h264d_regs[] = {
	128, 129, 130, 131, 132, 133, 134, 135, 136, 137, 138, 139, 140,
	141, 142, 161, 163, 164, 165, 166, 167, 168, 169, 170, 171, 172,
	173, 174, 175, 176, 177, 178, 179, 180, 181, 182, 183, 184, 185,
	186, 187, 188, 189, 190, 191, 192, 193, 194, 195, 196, 197, 198,
	199,
};

static const u16 rk_mpp_rkvdec_h265d_regs[] = {
	128, 129, 130, 131, 132, 133, 134, 135, 136, 137, 138, 139, 140,
	141, 142, 161, 163, 164, 165, 166, 167, 168, 169, 170, 171, 172,
	173, 174, 175, 176, 177, 178, 179, 180, 181, 182, 183, 184, 185,
	186, 187, 188, 189, 190, 191, 192, 193, 194, 195, 196, 197, 198,
	199,
};

static const u16 rk_mpp_rkvdec_vp9d_regs[] = {
	128, 129, 130, 131, 132, 133, 134, 135, 136, 137, 138, 139, 140,
	141, 142, 160, 162, 164, 165, 166, 167, 168, 169, 170, 171, 172,
	180, 181, 182, 183, 184, 185, 186, 187, 188, 189, 190, 191, 192,
	193, 194, 195, 196, 197, 198, 199,
};

static const u16 rk_mpp_rkvdec_avs2d_regs[] = {
	128, 129, 130, 131, 132, 133, 134, 135, 136, 137, 138, 139, 140,
	141, 142, 161, 163, 164, 165, 166, 167, 168, 169, 170, 171, 172,
	173, 174, 175, 176, 177, 178, 179, 180, 181, 182, 183, 184, 185,
	186, 187, 188, 189, 190, 191, 192, 193, 194, 195, 196, 197, 198,
	199,
};

static const struct rk_mpp_trans_table rk_mpp_rkvdec_tables[] = {
	[RK_MPP_RKVDEC_FMT_H265D] = {
		.regs = rk_mpp_rkvdec_h265d_regs,
		.count = ARRAY_SIZE(rk_mpp_rkvdec_h265d_regs),
	},
	[RK_MPP_RKVDEC_FMT_H264D] = {
		.regs = rk_mpp_rkvdec_h264d_regs,
		.count = ARRAY_SIZE(rk_mpp_rkvdec_h264d_regs),
	},
	[RK_MPP_RKVDEC_FMT_VP9D] = {
		.regs = rk_mpp_rkvdec_vp9d_regs,
		.count = ARRAY_SIZE(rk_mpp_rkvdec_vp9d_regs),
	},
	[RK_MPP_RKVDEC_FMT_AVS2] = {
		.regs = rk_mpp_rkvdec_avs2d_regs,
		.count = ARRAY_SIZE(rk_mpp_rkvdec_avs2d_regs),
	},
};

static const u16 rk_mpp_av1_vcd_regs[] = {
	65, 67, 69, 71, 73, 75, 77, 79, 81, 83, 85, 87, 89, 91,
	93, 95, 97, 99, 101, 103, 105, 107, 109, 111, 113, 115,
	117, 133, 135, 137, 139, 141, 143, 145, 147, 167, 169, 171,
	173, 175, 177, 179, 183, 190, 192, 194, 196, 198, 200, 202,
	204, 224, 226, 228, 230, 232, 234, 236, 238, 326, 328, 339,
	341, 348, 350, 505, 507,
};

static const u16 rk_mpp_av1_cache_regs[] = {
	13, 18, 23, 28, 33, 38, 43, 48, 53, 58, 63, 68, 73, 78, 83,
	88, 134, 135, 138, 139, 142, 143, 146, 147,
};

static const u16 rk_mpp_av1_afbc_regs[] = {
	32, 33, 34, 35, 48, 49, 50, 51, 96, 97, 98, 99,
};

/* VCD words, besides the output address, that size the AFBC output. */
static const u16 rk_mpp_av1_afbc_geometry_regs[] = {
	RK_MPP_AV1_DIMENSIONS_WORD,
	RK_MPP_AV1_BIT_DEPTH_WORD,
	RK_MPP_AV1_PADDING_WORD,
};

static const struct rk_mpp_trans_table rk_mpp_av1_afbc_geometry = {
	.regs = rk_mpp_av1_afbc_geometry_regs,
	.count = ARRAY_SIZE(rk_mpp_av1_afbc_geometry_regs),
};

static const struct rk_mpp_trans_table rk_mpp_av1_tables[] = {
	{
		.regs = rk_mpp_av1_vcd_regs,
		.count = ARRAY_SIZE(rk_mpp_av1_vcd_regs),
	},
	{
		.regs = rk_mpp_av1_cache_regs,
		.count = ARRAY_SIZE(rk_mpp_av1_cache_regs),
	},
	{
		.regs = rk_mpp_av1_afbc_regs,
		.count = ARRAY_SIZE(rk_mpp_av1_afbc_regs),
	},
};

/* RK3588 VDPU381 link hardware, matching vendor rkvdec_link_v2_hw_info. */
static const struct rk_mpp_rkvdec2_link_info rk_mpp_rkvdec2_vdpu381_link_info = {
	.table_words = 218,
	.next_word = 0,
	.readback_word = 1,
	.debug_word = -1,
	.seg0_word = -1,
	.seg1_word = -1,
	.seg2_word = -1,
	.second_en_word = 8,
	.irq_status_word = 180,
	.cycle_word = 195,
	.write_part_count = 6,
	.read_part_count = 2,
	.write_parts = {
		{ .table_word = 4, .reg_word = 8, .word_count = 28 },
		{ .table_word = 32, .reg_word = 64, .word_count = 52 },
		{ .table_word = 84, .reg_word = 128, .word_count = 16 },
		{ .table_word = 100, .reg_word = 160, .word_count = 48 },
		{ .table_word = 148, .reg_word = 224, .word_count = 16 },
		{ .table_word = 164, .reg_word = 256, .word_count = 16 },
	},
	.read_parts = {
		{ .table_word = 180, .reg_word = 224, .word_count = 10 },
		{ .table_word = 190, .reg_word = 258, .word_count = 28 },
	},
	.irq_base = 0x00,
	.err_mask = 0xf0,
};

static const u16 rk_mpp_rkvenc_pic_regs[] = {
	0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,
	12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23,
};

static const u16 rk_mpp_rkvenc_osd_regs[] = {
	20, 21, 22, 23, 24, 25, 26, 27,
};

static const struct rk_mpp_trans_table rk_mpp_rkvenc_pic_tables[] = {
	[RK_MPP_RKVENC_FMT_H264E] = {
		.regs = rk_mpp_rkvenc_pic_regs,
		.count = ARRAY_SIZE(rk_mpp_rkvenc_pic_regs),
	},
	[RK_MPP_RKVENC_FMT_H265E] = {
		.regs = rk_mpp_rkvenc_pic_regs,
		.count = ARRAY_SIZE(rk_mpp_rkvenc_pic_regs),
	},
};

static const struct rk_mpp_trans_table rk_mpp_rkvenc_osd_tables[] = {
	[RK_MPP_RKVENC_FMT_H264E] = {
		.regs = rk_mpp_rkvenc_osd_regs,
		.count = ARRAY_SIZE(rk_mpp_rkvenc_osd_regs),
	},
	[RK_MPP_RKVENC_FMT_H265E] = {
		.regs = rk_mpp_rkvenc_osd_regs,
		.count = ARRAY_SIZE(rk_mpp_rkvenc_osd_regs),
	},
};

static bool rk_mpp_rkvdec2_ccu_mode_valid(u32 mode)
{
	return mode == RK_MPP_RKVDEC_CCU_MODE_SOFT ||
	       mode == RK_MPP_RKVDEC_CCU_MODE_HARD;
}

static u32 rk_mpp_rkvdec2_normalize_ccu_mode(u32 mode)
{
	if (rk_mpp_rkvdec2_ccu_mode_valid(mode))
		return mode;

	return RK_MPP_RKVDEC_CCU_MODE_SOFT;
}

static bool rk_mpp_rkvdec2_soft_ccu_enabled(const struct rk_mpp_hw *hw)
{
	return hw && hw->ccu_node &&
	       hw->rkvdec_ccu_mode == RK_MPP_RKVDEC_CCU_MODE_SOFT;
}

static bool rk_mpp_rkvdec2_hard_ccu_enabled(const struct rk_mpp_hw *hw)
{
	return hw && hw->ccu_node &&
	       hw->rkvdec_ccu_mode == RK_MPP_RKVDEC_CCU_MODE_HARD;
}

static void rk_mpp_session_get(struct rk_mpp_session *session)
{
	refcount_inc(&session->refs);
}

static void rk_mpp_session_put(struct rk_mpp_session *session)
{
	if (session && refcount_dec_and_test(&session->refs))
		kfree(session);
}

static bool rk_mpp_hw_usable(const struct rk_mpp_hw *hw)
{
	return READ_ONCE(hw->online) && !READ_ONCE(hw->recovery_failed);
}

/*
 * Session close and RESET_SESSION cancel a healthy frame for administrative
 * reasons.  Preempting it means pulsing the reset lines of an engine that is
 * still issuing bus transactions: this driver runs no engine-level stop in
 * front of the pulse (the vendor has one for RKVENC2 and RKVDEC2), and nothing
 * idles the core's bus port around it.  On
 * a core whose pulse cannot be proven to retire DMA the reset also ends in
 * terminal isolation, which costs every user that engine until reboot.  Such
 * an abort therefore lets the frame retire by itself first, on every core, so
 * that only a frame which is already overdue is ever reset.  A core that is
 * already offline or quarantined has nothing left to preserve.
 */
static bool
rk_mpp_hw_abort_defers_to_frame(const struct rk_mpp_hw *hw,
				enum rk_mpp_activation_transition_reason reason)
{
	if (reason != RK_MPP_TRANSITION_SESSION_CLOSE &&
	    reason != RK_MPP_TRANSITION_SESSION_RESET)
		return false;

	return rk_mpp_hw_usable(hw);
}

/*
 * Debug-build contract guard for the wedge class where a store to a
 * clock-gated register file stalls the AXI/AHB interconnect and the CPU hangs
 * mid-write — the 2026-07-29 soft-CCU arm/start split and the 2026-07-30
 * group-power/autosuspend races both ended this way, silently, with no panic
 * or trace. power_count is nonzero exactly while a block's clocks are enabled
 * (rk_mpp_hw_power_on/off bracket it), so MMIO with power_count <= 0 is the
 * precondition of that stall. Assert it loudly at the point of the write
 * instead of hanging one store later. One atomic read; WARN_ONCE keeps a
 * regressed hot path from flooding. Compiled only where the rewrite KUnit or
 * lockdep debug config is on, so production builds carry no overhead.
 */
static inline void rk_mpp_hw_assert_powered(const struct rk_mpp_hw *hw)
{
#if IS_ENABLED(CONFIG_ROCKCHIP_MPP_REWRITE_KUNIT_TEST) || \
	IS_ENABLED(CONFIG_PROVE_LOCKING)
	if (!hw)
		return;
	/* WARN bypasses pr_fmt, so spell the module prefix out to match. */
	WARN_ONCE(atomic_read(&hw->power_count) <= 0,
		  KBUILD_MODNAME ": MMIO to %s with clocks gated (power_count=%d)\n",
		  hw->dev ? dev_name(hw->dev) : "<unbound>",
		  atomic_read(&hw->power_count));
#endif
}

static bool rk_mpp_hw_is_cluster_coordinator(const struct rk_mpp_hw *hw)
{
	return hw && hw->match && hw->match->type == RK_MPP_DEVICE_BUTT;
}

static struct device_node *
rk_mpp_hw_cluster_identity(const struct rk_mpp_hw *hw)
{
	if (!hw)
		return NULL;
	if (hw->ccu_node)
		return hw->ccu_node;
	if (rk_mpp_hw_is_cluster_coordinator(hw) && hw->dev)
		return hw->dev->of_node;

	return NULL;
}

static void rk_mpp_cluster_init(struct rk_mpp_cluster *cluster,
				struct device_node *node)
{
	cluster->node = node;
	cluster->member_type = RK_MPP_DEVICE_BUTT;
	INIT_LIST_HEAD(&cluster->members);
}

static int rk_mpp_cluster_validate_ccu(const struct rk_mpp_cluster *cluster,
				       const struct rk_mpp_hw *ccu)
{
	if (!cluster || !ccu)
		return -EINVAL;
	if (READ_ONCE(ccu->cluster) != cluster ||
	    READ_ONCE(cluster->coordinator) != ccu)
		return -EXDEV;

	return 0;
}

static int rk_mpp_cluster_validate_job(const struct rk_mpp_cluster *cluster,
				       const struct rk_mpp_job *job)
{
	int ret;

	if (!job || !job->current_activation->selected_hw)
		return -EINVAL;
	ret = rk_mpp_cluster_validate_ccu(cluster, rk_mpp_job_resources(job)->rkvdec_ccu);
	if (ret)
		return ret;
	if (READ_ONCE(job->current_activation->selected_hw->cluster) != cluster)
		return -EXDEV;

	return 0;
}

/* The caller transfers one OF-node reference only when a slot is added. */
static struct rk_mpp_cluster *
rk_mpp_cluster_get_locked(struct rk_mpp_service *srv,
			  struct device_node *node, bool *added)
{
	struct rk_mpp_cluster *cluster;
	u32 i;

	lockdep_assert_held(&srv->hw_lock);
	*added = false;
	for (i = 0; i < srv->cluster_count; i++) {
		cluster = &srv->clusters[i];
		if (cluster->node == node)
			return cluster;
	}
	if (srv->cluster_count >= ARRAY_SIZE(srv->clusters))
		return ERR_PTR(-ENOSPC);

	cluster = &srv->clusters[srv->cluster_count++];
	rk_mpp_cluster_init(cluster, node);
	*added = true;

	return cluster;
}

static void rk_mpp_cluster_rebuild_locked(struct rk_mpp_cluster *cluster)
{
	struct rk_mpp_reset_domain *reset_domain = NULL;
	struct rk_mpp_hw *coordinator = NULL;
	struct rk_mpp_hw *member;

	cluster->member_type = RK_MPP_DEVICE_BUTT;
	cluster->member_count = 0;
	cluster->core_count = 0;

	list_for_each_entry(member, &cluster->members, cluster_link) {
		cluster->member_count++;
		if (rk_mpp_hw_is_cluster_coordinator(member)) {
			/*
			 * A replacement may attach while the old coordinator is
			 * draining after leaving hw_list. The newest attachment is
			 * the construction view; two published coordinators remain
			 * an invariant violation.
			 */
			WARN_ON_ONCE(coordinator &&
				     (READ_ONCE(coordinator->online) ||
				      !list_empty(&coordinator->link)) &&
				     (READ_ONCE(member->online) ||
				      !list_empty(&member->link)));
			coordinator = member;
		} else {
			if (cluster->core_count)
				WARN_ON_ONCE(cluster->member_type !=
					     member->match->type);
			else
				cluster->member_type = member->match->type;
			cluster->core_count++;
		}

		if (reset_domain)
			WARN_ON_ONCE(reset_domain != member->reset_domain);
		else
			reset_domain = member->reset_domain;
	}

	/* A sibling core may be starting a job: it must never see these empty. */
	WRITE_ONCE(cluster->coordinator, coordinator);
	WRITE_ONCE(cluster->reset_domain, reset_domain);
}

static int
rk_mpp_cluster_register_member_locked(struct rk_mpp_cluster *cluster,
				      struct rk_mpp_hw *hw)
{
	struct device_node *identity = rk_mpp_hw_cluster_identity(hw);
	bool coordinator = rk_mpp_hw_is_cluster_coordinator(hw);

	lockdep_assert_held(&hw->srv->hw_lock);
	if (!identity || identity != cluster->node || !hw->reset_domain)
		return -EINVAL;
	if (hw->cluster || !list_empty(&hw->cluster_link))
		return -EEXIST;
	if (coordinator && cluster->coordinator &&
	    (READ_ONCE(cluster->coordinator->online) ||
	     !list_empty(&cluster->coordinator->link)))
		return -EEXIST;
	if (!coordinator && cluster->core_count &&
	    cluster->member_type != hw->match->type)
		return -EXDEV;
	if (cluster->reset_domain &&
	    cluster->reset_domain != hw->reset_domain)
		return -EXDEV;

	list_add_tail(&hw->cluster_link, &cluster->members);
	WRITE_ONCE(hw->cluster, cluster);
	rk_mpp_cluster_rebuild_locked(cluster);

	return 0;
}

static int rk_mpp_cluster_unregister_member_locked(struct rk_mpp_hw *hw)
{
	struct rk_mpp_cluster *cluster = hw->cluster;

	lockdep_assert_held(&hw->srv->hw_lock);
	if (!cluster)
		return 0;
	if (WARN_ON_ONCE(list_empty(&hw->cluster_link)))
		return -ENOENT;

	list_del_init(&hw->cluster_link);
	WRITE_ONCE(hw->cluster, NULL);
	rk_mpp_cluster_rebuild_locked(cluster);

	return 0;
}

/*
 * Publish a fully acquired member into the stable service-owned cluster. No
 * later probe step can fail after this helper succeeds. A newly allocated,
 * still-empty slot is rolled back if its first member cannot be attached.
 */
static int rk_mpp_hw_init_cluster_locked(struct rk_mpp_hw *hw)
{
	struct rk_mpp_service *srv = hw->srv;
	struct device_node *identity = rk_mpp_hw_cluster_identity(hw);
	struct device_node *identity_ref;
	struct rk_mpp_cluster *cluster;
	bool added;
	int ret;

	lockdep_assert_held(&srv->hw_lock);
	if (!identity)
		return 0;
	if (WARN_ON_ONCE(hw->cluster || !list_empty(&hw->cluster_link)))
		return -EEXIST;

	identity_ref = of_node_get(identity);
	if (!identity_ref)
		return -ENODEV;
	cluster = rk_mpp_cluster_get_locked(srv, identity_ref, &added);
	if (IS_ERR(cluster) || !added)
		of_node_put(identity_ref);
	if (IS_ERR(cluster))
		return PTR_ERR(cluster);

	ret = rk_mpp_cluster_register_member_locked(cluster, hw);
	if (ret && added) {
		WARN_ON_ONCE(!list_empty(&cluster->members));
		WARN_ON_ONCE(cluster != &srv->clusters[srv->cluster_count - 1]);
		cluster->node = NULL;
		srv->cluster_count--;
		of_node_put(identity_ref);
	}

	return ret;
}

static bool
rk_mpp_cluster_contains_published_view_locked(struct rk_mpp_service *srv,
					      struct rk_mpp_cluster *cluster)
{
	struct rk_mpp_hw *hw;

	lockdep_assert_held(&srv->hw_lock);
	list_for_each_entry(hw, &srv->hw_list, link) {
		if (rk_mpp_hw_cluster_identity(hw) == cluster->node &&
		    hw->cluster != cluster)
			return false;
	}

	return true;
}

static u32
rk_mpp_cluster_dma_group_count_locked(const struct rk_mpp_cluster *cluster)
{
	struct rk_mpp_hw *previous;
	struct rk_mpp_hw *member;
	u32 count = 0;

	list_for_each_entry(member, &cluster->members, cluster_link) {
		bool seen = false;

		if (!member->dma_group)
			continue;
		list_for_each_entry(previous, &cluster->members, cluster_link) {
			if (previous == member)
				break;
			if (previous->dma_group == member->dma_group) {
				seen = true;
				break;
			}
		}
		if (!seen)
			count++;
	}

	return count;
}

static void rk_mpp_clusters_destroy(struct rk_mpp_service *srv)
{
	u32 i;

	for (i = 0; i < srv->cluster_count; i++) {
		struct rk_mpp_cluster *cluster = &srv->clusters[i];

		WARN_ON_ONCE(cluster->member_count ||
			     !list_empty(&cluster->members));
		of_node_put(cluster->node);
		cluster->node = NULL;
	}
	srv->cluster_count = 0;
}

static bool rk_mpp_hw_ccu_online_locked(struct rk_mpp_service *srv,
					struct rk_mpp_hw *core)
{
	struct rk_mpp_hw *hw;

	if (!core->ccu_node)
		return true;

	list_for_each_entry(hw, &srv->hw_list, link) {
		if (hw->dev->of_node == core->ccu_node &&
		    rk_mpp_hw_usable(hw))
			return true;
	}

	return false;
}

static bool
rk_mpp_rkvdec2_hard_ccu_dma_ready_locked(struct rk_mpp_service *srv,
					 struct rk_mpp_hw *core)
{
	struct rk_mpp_hw *hw;

	if (!rk_mpp_rkvdec2_hard_ccu_enabled(core))
		return true;

	list_for_each_entry(hw, &srv->hw_list, link) {
		if (!rk_mpp_hw_usable(hw) || hw == core ||
		    hw->ccu_node != core->ccu_node)
			continue;
		if (!rk_mpp_rkvdec2_hard_ccu_enabled(hw) ||
		    hw->iommu_domain != core->iommu_domain)
			return false;
	}

	return true;
}

static bool
rk_mpp_job_hw_available_locked(struct rk_mpp_service *srv,
			       const struct rk_mpp_job *job)
{
	return job->current_activation->selected_hw &&
	       rk_mpp_hw_usable(job->current_activation->selected_hw) &&
	       rk_mpp_hw_ccu_online_locked(srv, job->current_activation->selected_hw) &&
	       rk_mpp_rkvdec2_hard_ccu_dma_ready_locked(srv, job->current_activation->selected_hw);
}

static bool rk_mpp_hw_ccu_online(struct rk_mpp_service *srv,
				 struct rk_mpp_hw *core)
{
	bool online;

	mutex_lock(&srv->hw_lock);
	online = rk_mpp_hw_ccu_online_locked(srv, core);
	mutex_unlock(&srv->hw_lock);

	return online;
}

static struct rk_mpp_hw *rk_mpp_hw_get_ccu_for_core(struct rk_mpp_service *srv,
						    struct rk_mpp_hw *core)
{
	struct rk_mpp_hw *hw;
	struct rk_mpp_hw *ccu = NULL;

	if (!core->ccu_node)
		return NULL;

	mutex_lock(&srv->hw_lock);
	list_for_each_entry(hw, &srv->hw_list, link) {
		if (hw->dev->of_node == core->ccu_node &&
		    rk_mpp_hw_usable(hw)) {
			refcount_inc(&hw->refs);
			ccu = hw;
			break;
		}
	}
	mutex_unlock(&srv->hw_lock);

	return ccu;
}

static void rk_mpp_refresh_hw_support_locked(struct rk_mpp_service *srv)
{
	struct rk_mpp_hw *hw;
	u32 support = 0;
	u32 count = 0;

	list_for_each_entry(hw, &srv->hw_list, link) {
		if (rk_mpp_hw_usable(hw) && hw->match->contributes_support &&
		    rk_mpp_hw_ccu_online_locked(srv, hw) &&
		    rk_mpp_rkvdec2_hard_ccu_dma_ready_locked(srv, hw) &&
		    hw->match->type < RK_MPP_DEVICE_BUTT) {
			support |= BIT(hw->match->type);
			count++;
		}
	}

	srv->hw_support = support;
	srv->bound_hw_count = count;
}

static u32 rk_mpp_get_hw_support(struct rk_mpp_service *srv)
{
	u32 support;

	mutex_lock(&srv->hw_lock);
	support = srv->hw_support;
	mutex_unlock(&srv->hw_lock);

	return support;
}

static void rk_mpp_hw_get(struct rk_mpp_hw *hw)
{
	if (hw)
		refcount_inc(&hw->refs);
}

static void rk_mpp_hw_put(struct rk_mpp_hw *hw)
{
	if (hw && refcount_dec_and_test(&hw->refs))
		complete(&hw->released);
}

static struct rk_mpp_activation *
rk_mpp_activation_alloc_successor(struct rk_mpp_job *job)
{
	struct rk_mpp_activation *activation;

	activation = kzalloc_obj(*activation, GFP_KERNEL);
	if (!activation)
		return NULL;
	rk_mpp_activation_storage_init(activation, job);

	return activation;
}

static void
rk_mpp_activation_free_unpublished(struct rk_mpp_activation *activation)
{
	if (!activation)
		return;
	if (WARN_ON_ONCE(!list_empty(&activation->job_link) ||
			 activation->selected_hw ||
			 activation->slot_state !=
				 RK_MPP_ACTIVATION_UNINSTALLED ||
			 activation->transition_reason !=
				 RK_MPP_TRANSITION_NONE ||
			 !rk_mpp_activation_closure_pristine(activation) ||
			 !rk_mpp_activation_refs_released(activation)))
		return;
	if (WARN_ON_ONCE(!refcount_dec_and_test(&activation->refs)))
		return;
	kfree(activation);
}

static bool rk_mpp_hw_is_idle(struct rk_mpp_hw *hw)
{
	unsigned long flags;
	bool idle;

	spin_lock_irqsave(&hw->lock, flags);
	idle = !rk_mpp_hw_active_job_locked(hw) &&
	       !hw->iommu_fault_pending;
	spin_unlock_irqrestore(&hw->lock, flags);

	return idle;
}

static u32 rk_mpp_hw_load(struct rk_mpp_hw *hw)
{
	return (rk_mpp_hw_is_idle(hw) ? 0 : 1) +
	       atomic_read(&hw->queued_job_count);
}

static u32 rk_mpp_hw_core_distance(const struct rk_mpp_hw *hw, u32 start)
{
	u32 core_id;

	if (hw->core_id < 0 || hw->core_id >= RK_MPP_CORE_COUNTER_COUNT)
		return U32_MAX;

	core_id = hw->core_id;
	return (core_id + RK_MPP_CORE_COUNTER_COUNT -
		(start % RK_MPP_CORE_COUNTER_COUNT)) %
	       RK_MPP_CORE_COUNTER_COUNT;
}

static bool rk_mpp_hw_tie_better(struct rk_mpp_hw *selected,
				 struct rk_mpp_hw *candidate, u32 start)
{
	if (!selected)
		return true;

	return rk_mpp_hw_core_distance(candidate, start) <
	       rk_mpp_hw_core_distance(selected, start);
}

static struct rk_mpp_hw *
rk_mpp_hw_get_for_client(struct rk_mpp_service *srv, u32 client_type,
			 bool prefer_idle)
{
	struct rk_mpp_hw *hw;
	struct rk_mpp_hw *selected = NULL;
	u32 selected_load = U32_MAX;
	u32 rr_start = srv->core_select_seq;

	mutex_lock(&srv->hw_lock);
	list_for_each_entry(hw, &srv->hw_list, link) {
		u32 load;

		if (!rk_mpp_hw_usable(hw) || !hw->match->contributes_support ||
		    hw->match->type != client_type)
			continue;
		if (!rk_mpp_hw_ccu_online_locked(srv, hw) ||
		    !rk_mpp_rkvdec2_hard_ccu_dma_ready_locked(srv, hw))
			continue;

		if (!prefer_idle) {
			selected = hw;
			break;
		}

		load = rk_mpp_hw_load(hw);
		if (!selected || load < selected_load ||
		    (load == selected_load &&
		     rk_mpp_hw_tie_better(selected, hw, rr_start))) {
			selected = hw;
			selected_load = load;
		}
	}
	if (selected) {
		refcount_inc(&selected->refs);
		if (prefer_idle && selected->core_id >= 0 &&
		    selected->core_id < RK_MPP_CORE_COUNTER_COUNT)
			srv->core_select_seq = selected->core_id + 1;
	}
	mutex_unlock(&srv->hw_lock);

	return selected;
}

static struct rk_mpp_hw *rk_mpp_hw_get_for_session(struct rk_mpp_session *session,
						   bool prefer_idle)
{
	return rk_mpp_hw_get_for_client(session->srv, session->client_type,
					prefer_idle);
}

static struct rk_mpp_hw *
rk_mpp_hw_get_for_map(struct rk_mpp_session *session, struct device *dev)
{
	struct rk_mpp_service *srv = session->srv;
	struct rk_mpp_hw *hw;
	struct rk_mpp_hw *selected = NULL;

	mutex_lock(&srv->hw_lock);
	list_for_each_entry(hw, &srv->hw_list, link) {
		if (!rk_mpp_hw_usable(hw) || !hw->match->contributes_support ||
		    hw->match->type != session->client_type || hw->dev != dev)
			continue;
		if (!rk_mpp_hw_ccu_online_locked(srv, hw) ||
		    !rk_mpp_rkvdec2_hard_ccu_dma_ready_locked(srv, hw))
			continue;

		refcount_inc(&hw->refs);
		selected = hw;
		break;
	}
	mutex_unlock(&srv->hw_lock);

	return selected;
}

static struct device *
rk_mpp_session_get_explicit_map_dev(struct rk_mpp_session *session)
{
	struct device *dev;

	mutex_lock(&session->lock);
	dev = get_device(session->explicit_map_dev);
	mutex_unlock(&session->lock);

	return dev;
}

static u32 rk_mpp_get_hw_id(struct rk_mpp_service *srv, u32 client_type)
{
	struct rk_mpp_hw *hw;
	u32 hw_id = 0;

	mutex_lock(&srv->hw_lock);
	list_for_each_entry(hw, &srv->hw_list, link) {
		if (rk_mpp_hw_usable(hw) && hw->match->contributes_support &&
		    rk_mpp_hw_ccu_online_locked(srv, hw) &&
		    rk_mpp_rkvdec2_hard_ccu_dma_ready_locked(srv, hw) &&
		    hw->match->type == client_type) {
			hw_id = hw->hw_id;
			break;
		}
	}
	mutex_unlock(&srv->hw_lock);

	return hw_id;
}

static int rk_mpp_alloc_core_id_locked(struct rk_mpp_service *srv,
				       const struct rk_mpp_hw_match *match,
				       int alias_id)
{
	struct rk_mpp_hw *hw;
	bool used[RK_MPP_CORE_COUNTER_COUNT] = {};
	int id;

	list_for_each_entry(hw, &srv->hw_list, link) {
		if (hw->match->type == match->type && hw->core_id >= 0 &&
		    hw->core_id < RK_MPP_CORE_COUNTER_COUNT)
			used[hw->core_id] = true;
	}

	if (alias_id >= 0) {
		if (alias_id >= RK_MPP_CORE_COUNTER_COUNT)
			return -ERANGE;

		return used[alias_id] ? -EEXIST : alias_id;
	}

	for (id = 0; id < RK_MPP_CORE_COUNTER_COUNT; id++) {
		if (!used[id])
			return id;
	}

	return -ENOSPC;
}

static int
rk_mpp_validate_core_mask_locked(struct rk_mpp_service *srv,
				 const struct rk_mpp_hw_match *match,
				 const struct device_node *ccu_node,
				 u32 core_mask)
{
	struct rk_mpp_hw *hw;

	if (!match->requires_core_mask)
		return 0;

	list_for_each_entry(hw, &srv->hw_list, link) {
		if (hw->match->type == match->type &&
		    hw->ccu_node == ccu_node && hw->core_mask & core_mask)
			return -EEXIST;
	}

	return 0;
}

static int rk_mpp_check_cmd_v1(__u32 cmd)
{
	bool found;

	found = cmd < MPP_CMD_QUERY_BUTT;
	found = (cmd >= MPP_CMD_INIT_BASE && cmd < MPP_CMD_INIT_BUTT) ? true : found;
	found = (cmd >= MPP_CMD_SEND_BASE && cmd < MPP_CMD_SEND_BUTT) ? true : found;
	found = (cmd >= MPP_CMD_POLL_BASE && cmd < MPP_CMD_POLL_BUTT) ? true : found;
	found = (cmd >= MPP_CMD_CONTROL_BASE && cmd < MPP_CMD_CONTROL_BUTT) ? true : found;

	return found ? 0 : -EINVAL;
}

static int rk_mpp_check_msg_flags(__u32 cmd, __u32 flags)
{
	__u32 allowed = RK_MPP_TRANSPORT_FLAGS;

	if (flags & ~RK_MPP_KNOWN_FLAGS)
		return -EINVAL;
	if (flags & MPP_FLAGS_SECURE_MODE)
		return -EOPNOTSUPP;

	if ((cmd >= MPP_CMD_SEND_BASE && cmd < MPP_CMD_SEND_BUTT &&
	     cmd != MPP_CMD_SET_SESSION_FD) ||
	    (cmd >= MPP_CMD_POLL_BASE && cmd < MPP_CMD_POLL_BUTT))
		allowed |= RK_MPP_JOB_FLAGS;
	if (cmd >= MPP_CMD_POLL_BASE && cmd < MPP_CMD_POLL_BUTT)
		allowed |= MPP_FLAGS_POLL_NON_BLOCK;

	return flags & ~allowed ? -EINVAL : 0;
}

static bool rk_mpp_cmd_is_poll(__u32 cmd)
{
	return cmd == MPP_CMD_POLL_HW_FINISH || cmd == MPP_CMD_POLL_HW_IRQ;
}

static int rk_mpp_job_check_poll_request(const struct rk_mpp_job *job,
					 __u32 cmd)
{
	if (rk_mpp_cmd_is_poll(cmd) && job->poll_cnt)
		return -EINVAL;

	return 0;
}

static int rk_mpp_poll_interrupt_result(int ret, bool progressed)
{
	if (ret == -ERESTARTSYS && progressed)
		return -EINTR;

	return ret;
}

static __u32 rk_mpp_get_cmd_butt(__u32 cmd)
{
	switch (cmd) {
	case MPP_CMD_QUERY_BASE:
		return MPP_CMD_QUERY_BUTT;
	case MPP_CMD_INIT_BASE:
		return MPP_CMD_INIT_BUTT;
	case MPP_CMD_SEND_BASE:
		return MPP_CMD_SEND_BUTT;
	case MPP_CMD_POLL_BASE:
		return MPP_CMD_POLL_BUTT;
	case MPP_CMD_CONTROL_BASE:
		return MPP_CMD_CONTROL_BUTT;
	default:
		return 0;
	}
}

struct rk_mpp_support_cmd {
	const char *name;
	__u32 cmd;
};

struct rk_mpp_support_device {
	const char *name;
	enum rk_mpp_device_type type;
};

static const struct rk_mpp_support_cmd rk_mpp_support_cmds[] = {
	{ "QUERY_HW_SUPPORT:", MPP_CMD_QUERY_HW_SUPPORT },
	{ "QUERY_HW_ID:", MPP_CMD_QUERY_HW_ID },
	{ "QUERY_CMD_SUPPORT:", MPP_CMD_QUERY_CMD_SUPPORT },
	{ "QUERY_BUTT:", MPP_CMD_QUERY_BUTT },
	{ NULL, 0 },
	{ "INIT_CLIENT_TYPE:", MPP_CMD_INIT_CLIENT_TYPE },
	{ "INIT_DRIVER_DATA:", MPP_CMD_INIT_DRIVER_DATA },
	{ "INIT_TRANS_TABLE:", MPP_CMD_INIT_TRANS_TABLE },
	{ "INIT_BUTT:", MPP_CMD_INIT_BUTT },
	{ NULL, 0 },
	{ "SET_REG_WRITE:", MPP_CMD_SET_REG_WRITE },
	{ "SET_REG_READ:", MPP_CMD_SET_REG_READ },
	{ "SET_REG_ADDR_OFFSET:", MPP_CMD_SET_REG_ADDR_OFFSET },
	{ "SET_RCB_INFO:", MPP_CMD_SET_RCB_INFO },
	{ "SET_SESSION_FD:", MPP_CMD_SET_SESSION_FD },
	{ "SEND_BUTT:", MPP_CMD_SEND_BUTT },
	{ NULL, 0 },
	{ "POLL_HW_FINISH:", MPP_CMD_POLL_HW_FINISH },
	{ "POLL_HW_IRQ:", MPP_CMD_POLL_HW_IRQ },
	{ "POLL_BUTT:", MPP_CMD_POLL_BUTT },
	{ NULL, 0 },
	{ "RESET_SESSION:", MPP_CMD_RESET_SESSION },
	{ "TRANS_FD_TO_IOVA:", MPP_CMD_TRANS_FD_TO_IOVA },
	{ "RELEASE_FD:", MPP_CMD_RELEASE_FD },
	{ "SEND_CODEC_INFO:", MPP_CMD_SEND_CODEC_INFO },
	{ "SET_ERR_REF_HACK:", MPP_CMD_SET_ERR_REF_HACK },
	{ "CONTROL_BUTT:", MPP_CMD_CONTROL_BUTT },
};

static const struct rk_mpp_support_device rk_mpp_support_devices[] = {
	{ "AV1DEC", RK_MPP_DEVICE_AV1DEC },
	{ "RKVDEC", RK_MPP_DEVICE_RKVDEC },
	{ "RKVENC", RK_MPP_DEVICE_RKVENC },
};

static void rk_mpp_msg_v1_to_request(const struct rk_mpp_msg_v1 *msg,
				     struct mpp_request *req)
{
	req->cmd = msg->cmd;
	req->flags = msg->flags;
	req->size = msg->size;
	req->offset = msg->offset;
	req->data = (void __user *)(uintptr_t)msg->data_ptr;
}

#if IS_ENABLED(CONFIG_PROC_FS)
static int rk_mpp_support_cmd_show(struct seq_file *s, void *unused)
{
	__u32 i;

	seq_puts(s, "------------- SUPPORT CMD -------------\n");
	for (i = 0; i < ARRAY_SIZE(rk_mpp_support_cmds); i++) {
		const struct rk_mpp_support_cmd *cmd = &rk_mpp_support_cmds[i];

		if (!cmd->name)
			seq_puts(s, "----\n");
		else
			seq_printf(s, "%-22s0x%08x\n", cmd->name, cmd->cmd);
	}

	return 0;
}

static int rk_mpp_support_device_show(struct seq_file *s, void *unused)
{
	struct rk_mpp_service *srv = s->private;
	u32 support = rk_mpp_get_hw_support(srv);
	u32 i;

	seq_puts(s, "---- SUPPORT DEVICES ----\n");
	for (i = 0; i < ARRAY_SIZE(rk_mpp_support_devices); i++) {
		const struct rk_mpp_support_device *device =
			&rk_mpp_support_devices[i];
		u32 hw_id;

		if (!(support & BIT(device->type)))
			continue;
		hw_id = rk_mpp_get_hw_id(srv, device->type);
		seq_printf(s, "DEVICE[%2u]:%-10s", device->type,
			   device->name);
		if (hw_id)
			seq_printf(s, "HW_ID:0x%08x", hw_id);
		seq_putc(s, '\n');
	}

	return 0;
}

static int rk_mpp_create_procfs(struct rk_mpp_service *srv)
{
	srv->procfs_root = proc_mkdir("mpp_service", NULL);
	if (IS_ERR_OR_NULL(srv->procfs_root)) {
		int ret = srv->procfs_root ? PTR_ERR(srv->procfs_root) : -ENOMEM;

		srv->procfs_root = NULL;
		return ret;
	}

	if (!proc_create_single("supports-cmd", 0444, srv->procfs_root,
				rk_mpp_support_cmd_show) ||
	    !proc_create_single("support_cmd", 0444, srv->procfs_root,
				rk_mpp_support_cmd_show) ||
	    !proc_create_single_data("supports-device", 0444,
				     srv->procfs_root,
				     rk_mpp_support_device_show, srv)) {
		proc_remove(srv->procfs_root);
		srv->procfs_root = NULL;
		return -ENOMEM;
	}

	return 0;
}

static void rk_mpp_remove_procfs(struct rk_mpp_service *srv)
{
	proc_remove(srv->procfs_root);
	srv->procfs_root = NULL;
}
#else
static int rk_mpp_create_procfs(struct rk_mpp_service *srv)
{
	return 0;
}

static void rk_mpp_remove_procfs(struct rk_mpp_service *srv)
{
}
#endif

static void rk_mpp_import_release(struct rk_mpp_import *import)
{
	if (import->sgt)
		dma_buf_unmap_attachment_unlocked(import->attach, import->sgt,
						  DMA_BIDIRECTIONAL);
	if (import->attach)
		dma_buf_detach(import->dmabuf, import->attach);
	if (import->dmabuf)
		dma_buf_put(import->dmabuf);
	if (import->dev)
		put_device(import->dev);
	if (import->srv)
		atomic_dec(&import->srv->import_count);
	kfree(import);
}

static void rk_mpp_import_put(struct rk_mpp_import *import)
{
	if (import && refcount_dec_and_test(&import->refs))
		rk_mpp_import_release(import);
}

static void rk_mpp_import_list_put(struct list_head *imports)
{
	struct rk_mpp_import *import, *tmp;

	list_for_each_entry_safe(import, tmp, imports, link) {
		list_del_init(&import->link);
		rk_mpp_import_put(import);
	}
}

static void rk_mpp_session_release_imports(struct rk_mpp_session *session)
{
	struct device *map_dev;
	LIST_HEAD(release_list);

	mutex_lock(&session->explicit_map_lock);
	mutex_lock(&session->lock);
	list_splice_init(&session->imports, &release_list);
	map_dev = session->explicit_map_dev;
	session->explicit_map_dev = NULL;
	mutex_unlock(&session->lock);

	rk_mpp_import_list_put(&release_list);
	put_device(map_dev);
	mutex_unlock(&session->explicit_map_lock);
}

static struct rk_mpp_import *
rk_mpp_find_import_locked(struct rk_mpp_session *session, int fd,
			  struct device *dev, struct dma_buf *dmabuf)
{
	struct rk_mpp_import *import;

	list_for_each_entry(import, &session->imports, link) {
		if (import->fd == fd && import->dev == dev &&
		    import->dmabuf == dmabuf)
			return import;
	}

	return NULL;
}

static void
rk_mpp_collect_stale_imports_locked(struct rk_mpp_session *session, int fd,
				    struct dma_buf *dmabuf,
				    struct list_head *stale_imports)
{
	struct rk_mpp_import *import, *tmp;

	list_for_each_entry_safe(import, tmp, &session->imports, link) {
		if (import->fd == fd && import->dmabuf != dmabuf)
			list_move_tail(&import->link, stale_imports);
	}
}

static int rk_mpp_dma_u32_span(dma_addr_t addr, size_t size)
{
	if (!size)
		return -EINVAL;
	if (addr > U32_MAX || size - 1 > U32_MAX - addr)
		return -EOVERFLOW;

	return 0;
}

static int rk_mpp_validate_clock_count(bool required, int count)
{
	if (count < 0)
		return count;
	if (required && !count)
		return -EINVAL;

	return count;
}

static int rk_mpp_validate_mmio_size(resource_size_t minimum, int count,
				     resource_size_t size)
{
	if (!minimum)
		return 0;
	if (count < 1 || size < minimum)
		return -EINVAL;

	return 0;
}

static int
rk_mpp_validate_mmio_layout(const struct rk_mpp_reg_layout *layout, int count,
			    const resource_size_t sizes[RK_MPP_MAX_HW_REGS])
{
	u32 i;

	if (!layout || !layout->region_count ||
	    layout->region_count > RK_MPP_MAX_HW_REGS)
		return -EINVAL;
	if (count < layout->region_count)
		return -EINVAL;

	for (i = 0; i < layout->region_count; i++) {
		if (!layout->regions[i].size ||
		    sizes[i] < layout->regions[i].size)
			return -EINVAL;
	}

	return 0;
}

static int rk_mpp_validate_hw_id(bool required, u32 expected, u32 actual)
{
	if (!required)
		return 0;
	if (!expected || actual != expected)
		return -ENODEV;

	return 0;
}

static int rk_mpp_validate_core_topology(bool ccu_required, bool ccu_present,
					 bool core_mask_required, u32 core_mask)
{
	u32 low_mask = core_mask & RK_MPP_RKVDEC_CCU_CORE_LOW_MASK;

	if (ccu_required && !ccu_present)
		return -EINVAL;
	if (core_mask_required &&
	    (hweight32(low_mask) != 1 ||
	     core_mask != (low_mask | low_mask << 16)))
		return -EINVAL;

	return 0;
}

static int rk_mpp_dma_contiguous_span(struct sg_table *sgt,
				      size_t required_size,
				      dma_addr_t *base)
{
	struct scatterlist *sg;
	dma_addr_t first = 0;
	dma_addr_t next = 0;
	size_t mapped = 0;
	unsigned int i;
	bool seen = false;

	if (!sgt || !sgt->sgl || !sgt->nents || !required_size || !base)
		return -EINVAL;

	for_each_sgtable_dma_sg(sgt, sg, i) {
		dma_addr_t addr = sg_dma_address(sg);
		size_t len = sg_dma_len(sg);
		int ret;

		ret = rk_mpp_dma_u32_span(addr, len);
		if (ret)
			return ret;
		if (!seen) {
			first = addr;
			next = addr;
			seen = true;
		}
		if (addr != next)
			return -ERANGE;
		if (check_add_overflow(mapped, len, &mapped))
			return -EOVERFLOW;
		next = addr + len;
	}

	if (!seen || mapped < required_size)
		return -ERANGE;

	*base = first;
	return 0;
}

static int rk_mpp_import_iova_at_offset(const struct rk_mpp_import *import,
					u32 offset, dma_addr_t *iova)
{
	if (!import || !import->dmabuf || !iova)
		return -EINVAL;
	if (offset >= import->dmabuf->size)
		return -ERANGE;
	if (check_add_overflow(import->iova, (dma_addr_t)offset, iova) ||
	    upper_32_bits(*iova))
		return -EOVERFLOW;

	return 0;
}

static int rk_mpp_job_iova_at_offset(const struct rk_mpp_job *job, u32 index,
				     const struct rk_mpp_import *import,
				     u32 offset, dma_addr_t *iova)
{
	/*
	 * Only VEPU580's bitstream-top register is an end-exclusive limit.
	 * libmpp through 1.0.11 programmed base + size there; broadening this
	 * compatibility exception to ordinary address registers admitted a
	 * one-past pointer that those engines can dereference directly.
	 */
	if (job && job->client_type == RK_MPP_DEVICE_RKVENC &&
	    index == RK_MPP_RKVENC_BS_TOP_WORD && import && import->dmabuf &&
	    offset == import->dmabuf->size) {
		if (!iova)
			return -EINVAL;
		if (check_add_overflow(import->iova, (dma_addr_t)offset, iova) ||
		    upper_32_bits(*iova))
			return -EOVERFLOW;
		return 0;
	}

	return rk_mpp_import_iova_at_offset(import, offset, iova);
}

static struct rk_mpp_import *
rk_mpp_find_iova_import_locked(struct rk_mpp_session *session,
			       struct device *dev, u32 iova)
{
	struct rk_mpp_import *import;

	list_for_each_entry(import, &session->imports, link) {
		dma_addr_t offset;

		if (import->dev != dev || !import->dmabuf ||
		    (dma_addr_t)iova < import->iova)
			continue;

		offset = (dma_addr_t)iova - import->iova;
		if (offset < import->dmabuf->size)
			return import;
	}

	return NULL;
}

static struct rk_mpp_import *rk_mpp_import_fd(struct rk_mpp_session *session,
					      int fd, struct device *map_dev,
					      u64 state_seq)
{
	struct rk_mpp_import *import;
	struct rk_mpp_import *existing = NULL;
	struct dma_buf *dmabuf;
	struct dma_buf_attachment *attach;
	struct sg_table *sgt;
	struct device *dev;
	dma_addr_t iova;
	bool stale_state;
	int ret;
	LIST_HEAD(stale_imports);

	dev = get_device(map_dev);
	if (!dev)
		return ERR_PTR(-ENODEV);

	dmabuf = dma_buf_get(fd);
	if (IS_ERR(dmabuf)) {
		put_device(dev);
		return ERR_CAST(dmabuf);
	}

	mutex_lock(&session->lock);
	if (session->state_seq != state_seq) {
		mutex_unlock(&session->lock);
		dma_buf_put(dmabuf);
		put_device(dev);
		return ERR_PTR(-ECANCELED);
	}
	existing = rk_mpp_find_import_locked(session, fd, dev, dmabuf);
	if (existing)
		refcount_inc(&existing->refs);
	rk_mpp_collect_stale_imports_locked(session, fd, dmabuf,
					    &stale_imports);
	mutex_unlock(&session->lock);
	rk_mpp_import_list_put(&stale_imports);
	if (existing) {
		dma_buf_put(dmabuf);
		put_device(dev);
		return existing;
	}

	attach = dma_buf_attach(dmabuf, dev);
	if (IS_ERR(attach)) {
		dma_buf_put(dmabuf);
		put_device(dev);
		return ERR_CAST(attach);
	}

	sgt = dma_buf_map_attachment_unlocked(attach, DMA_BIDIRECTIONAL);
	if (IS_ERR(sgt)) {
		dma_buf_detach(dmabuf, attach);
		dma_buf_put(dmabuf);
		put_device(dev);
		return ERR_CAST(sgt);
	}
	ret = rk_mpp_dma_contiguous_span(sgt, dmabuf->size, &iova);
	if (ret) {
		dev_err_ratelimited(dev,
				    "reject dma-buf fd %d DMA span: %d (nents %u size %zu)\n",
				    fd, ret, sgt->nents, dmabuf->size);
		dma_buf_unmap_attachment_unlocked(attach, sgt,
						  DMA_BIDIRECTIONAL);
		dma_buf_detach(dmabuf, attach);
		dma_buf_put(dmabuf);
		put_device(dev);
		return ERR_PTR(ret);
	}

	import = kzalloc(sizeof(*import), GFP_KERNEL);
	if (!import) {
		dma_buf_unmap_attachment_unlocked(attach, sgt,
						  DMA_BIDIRECTIONAL);
		dma_buf_detach(dmabuf, attach);
		dma_buf_put(dmabuf);
		put_device(dev);
		return ERR_PTR(-ENOMEM);
	}

	import->fd = fd;
	import->dev = dev;
	import->dmabuf = dmabuf;
	import->attach = attach;
	import->sgt = sgt;
	import->iova = iova;
	refcount_set(&import->refs, 2);
	INIT_LIST_HEAD(&import->link);

	mutex_lock(&session->lock);
	stale_state = session->state_seq != state_seq;
	if (!stale_state) {
		existing = rk_mpp_find_import_locked(session, fd, dev, dmabuf);
		if (existing)
			refcount_inc(&existing->refs);
		rk_mpp_collect_stale_imports_locked(session, fd, dmabuf,
						    &stale_imports);
		if (!existing) {
			import->srv = session->srv;
			atomic_inc(&session->srv->import_count);
			list_add_tail(&import->link, &session->imports);
		}
	}
	mutex_unlock(&session->lock);
	rk_mpp_import_list_put(&stale_imports);
	if (stale_state) {
		rk_mpp_import_release(import);
		return ERR_PTR(-ECANCELED);
	}
	if (existing) {
		rk_mpp_import_release(import);
		return existing;
	}
	return import;
}

static int rk_mpp_release_fd_locked(struct rk_mpp_session *session, int fd)
{
	struct rk_mpp_import *import, *tmp;
	struct device *map_dev = NULL;
	LIST_HEAD(release_list);
	bool found = false;

	mutex_lock(&session->lock);
	list_for_each_entry_safe(import, tmp, &session->imports, link) {
		if (import->fd != fd)
			continue;
		list_move_tail(&import->link, &release_list);
		found = true;
	}
	if (found && list_empty(&session->imports)) {
		map_dev = session->explicit_map_dev;
		session->explicit_map_dev = NULL;
	}
	mutex_unlock(&session->lock);

	if (!found)
		return -EINVAL;

	rk_mpp_import_list_put(&release_list);
	put_device(map_dev);

	return 0;
}

#if IS_ENABLED(CONFIG_ROCKCHIP_MPP_REWRITE_KUNIT_TEST)
static int rk_mpp_release_fd(struct rk_mpp_session *session, int fd)
{
	int ret;

	mutex_lock(&session->explicit_map_lock);
	ret = rk_mpp_release_fd_locked(session, fd);
	mutex_unlock(&session->explicit_map_lock);

	return ret;
}
#endif

static int rk_mpp_fd_array_count(const struct mpp_request *req, u32 *count)
{
	if (!req->size || req->size >
			RK_MPP_MAX_REG_TRANS_NUM * sizeof(u32) ||
	    req->size % sizeof(u32))
		return -EINVAL;

	*count = req->size / sizeof(u32);

	return 0;
}

static int rk_mpp_trans_fd_to_iova(struct rk_mpp_session *session,
				   struct mpp_request *req)
{
	struct rk_mpp_service *srv = session->srv;
	struct rk_mpp_hw *map_hw = NULL;
	struct device *map_dev;
	u32 data[RK_MPP_MAX_REG_TRANS_NUM];
	u64 state_seq;
	u32 count;
	u32 i;
	int ret;

	mutex_lock(&session->explicit_map_lock);
	mutex_lock(&session->lock);
	if (!session->initialized) {
		ret = -EINVAL;
		goto unlock_session;
	}
	state_seq = session->state_seq;
	mutex_unlock(&session->lock);
	ret = rk_mpp_fd_array_count(req, &count);
	if (ret)
		goto unlock_explicit_map;

	memset(data, 0, sizeof(data));
	if (copy_from_user(data, req->data, req->size)) {
		ret = -EINVAL;
		goto unlock_explicit_map;
	}

	map_dev = rk_mpp_session_get_explicit_map_dev(session);
	if (map_dev)
		map_hw = rk_mpp_hw_get_for_map(session, map_dev);
	else
		map_hw = rk_mpp_hw_get_for_session(session, false);
	put_device(map_dev);
	if (!map_hw) {
		ret = -ENODEV;
		goto unlock_explicit_map;
	}

	for (i = 0; i < count; i++) {
		struct rk_mpp_import *import;

		import = rk_mpp_import_fd(session, data[i], map_hw->dev,
					  state_seq);
		if (IS_ERR(import)) {
			ret = PTR_ERR(import);
			ret = ret == -ECANCELED ? ret : -EINVAL;
			goto put_map_hw;
		}
		data[i] = lower_32_bits(import->iova);
		rk_mpp_import_put(import);
	}

	/* Usability of the CCU/DMA state must be sampled under hw_lock. */
	mutex_lock(&srv->hw_lock);
	if (!rk_mpp_hw_usable(map_hw) ||
	    !map_hw->match->contributes_support ||
	    map_hw->match->type != session->client_type ||
	    !rk_mpp_hw_ccu_online_locked(srv, map_hw) ||
	    !rk_mpp_rkvdec2_hard_ccu_dma_ready_locked(srv, map_hw)) {
		mutex_unlock(&srv->hw_lock);
		ret = -ENODEV;
		goto put_map_hw;
	}
	mutex_unlock(&srv->hw_lock);

	/*
	 * Publish the translated IOVAs with no driver-global lock held.  A
	 * user page fault here is unbounded (uffd-wp, a FUSE-backed mapping, a
	 * swap-in), and srv->hw_lock gates job admission and hardware
	 * completion for every session on the device.  session->
	 * explicit_map_lock is still held, so a racing RELEASE_FD cannot
	 * unmap an IOVA before it is returned.
	 */
	if (copy_to_user(req->data, data, req->size)) {
		ret = -EINVAL;
		goto put_map_hw;
	}

	mutex_lock(&session->lock);
	if (session->state_seq != state_seq) {
		ret = -ECANCELED;
	} else if (session->explicit_map_dev &&
		   session->explicit_map_dev != map_hw->dev) {
		ret = -ENODEV;
	} else {
		if (!session->explicit_map_dev)
			session->explicit_map_dev = get_device(map_hw->dev);
		ret = 0;
	}
	mutex_unlock(&session->lock);

put_map_hw:
	rk_mpp_hw_put(map_hw);
unlock_explicit_map:
	mutex_unlock(&session->explicit_map_lock);

	return ret;

unlock_session:
	mutex_unlock(&session->lock);
	goto unlock_explicit_map;
}

static int rk_mpp_release_fds(struct rk_mpp_session *session,
			      struct mpp_request *req)
{
	u32 data[RK_MPP_MAX_REG_TRANS_NUM];
	u32 count;
	u32 i;
	int ret;

	ret = rk_mpp_fd_array_count(req, &count);
	if (ret)
		return ret;

	memset(data, 0, sizeof(data));
	if (copy_from_user(data, req->data, req->size))
		return -EINVAL;

	mutex_lock(&session->explicit_map_lock);
	for (i = 0; i < count; i++) {
		ret = rk_mpp_release_fd_locked(session, data[i]);
		if (ret)
			break;
	}
	mutex_unlock(&session->explicit_map_lock);

	return ret;
}

static int rk_mpp_copy_in_discard(struct mpp_request *req)
{
	u8 stack_buf[128];
	void *buf = stack_buf;
	int ret = 0;

	if (!req->size)
		return 0;
	if (req->size > PAGE_SIZE)
		return -ENOMEM;
	if (req->size > sizeof(stack_buf)) {
		buf = kmalloc(req->size, GFP_KERNEL);
		if (!buf)
			return -ENOMEM;
	}

	if (copy_from_user(buf, req->data, req->size))
		ret = -EINVAL;

	if (buf != stack_buf)
		kfree(buf);

	return ret;
}

static u32 rk_mpp_session_rcb_limit(const struct rk_mpp_session *session)
{
	if (session->client_type == RK_MPP_DEVICE_RKVENC)
		return RK_MPP_RKVENC_MAX_RCB_ELEMS;

	return RK_MPP_MAX_RCB_ELEMS;
}

static u32 rk_mpp_session_codec_info_limit(const struct rk_mpp_session *session)
{
	switch (session->client_type) {
	case RK_MPP_DEVICE_RKVDEC:
		return RK_MPP_DEC_INFO_BUTT;
	case RK_MPP_DEVICE_RKVENC:
		return RK_MPP_ENC_INFO_BUTT;
	default:
		return RK_MPP_CODEC_INFO_MAX;
	}
}

static int rk_mpp_store_codec_info(struct rk_mpp_session *session,
				   const struct mpp_request *req)
{
	struct rk_mpp_codec_info_elem elems[RK_MPP_CODEC_INFO_MAX] = {};
	u32 limit = rk_mpp_session_codec_info_limit(session);
	u32 count;
	u32 i;

	if (!req->size)
		return 0;
	if (!req->data)
		return -EINVAL;

	count = req->size / sizeof(elems[0]);
	if (count > ARRAY_SIZE(elems))
		count = ARRAY_SIZE(elems);
	if (count > limit)
		count = limit;
	if (!count)
		return 0;

	if (copy_from_user(elems, req->data, count * sizeof(elems[0])))
		return -EINVAL;

	mutex_lock(&session->lock);
	for (i = 0; i < count; i++) {
		u32 type = elems[i].type;
		u32 flag = elems[i].flag;

		if (type > 0 && type < limit &&
		    flag > RK_MPP_CODEC_INFO_FLAG_NULL &&
		    flag < RK_MPP_CODEC_INFO_FLAG_BUTT) {
			session->codec_info[type].flag = flag;
			session->codec_info[type].val = elems[i].data;
		}
	}
	mutex_unlock(&session->lock);

	return 0;
}

static bool rk_mpp_cmd_copies_payload(u32 cmd)
{
	switch (cmd) {
	case MPP_CMD_SET_REG_WRITE:
	case MPP_CMD_SET_REG_ADDR_OFFSET:
	case MPP_CMD_SET_RCB_INFO:
		return true;
	default:
		return false;
	}
}

static int rk_mpp_request_check_reg_span(const struct mpp_request *req)
{
	if (!req->size)
		return 0;
	if (req->offset > RK_MPP_MAX_REG_IMAGE_BYTES ||
	    req->size > RK_MPP_MAX_REG_IMAGE_BYTES - req->offset)
		return -ENOMEM;

	return 0;
}

static int
rk_mpp_job_request_reg_region(struct rk_mpp_job *job,
			      const struct mpp_request *req,
			      u32 *region_index, u32 *region_offset)
{
	const struct rk_mpp_reg_layout *layout =
		rk_mpp_reg_layout_for_type(job->client_type);

	if (!layout) {
		int ret = rk_mpp_request_check_reg_span(req);

		if (ret)
			return ret;
		*region_index = 0;
		*region_offset = req->offset;
		return 0;
	}

	return rk_mpp_reg_region_for_span(layout, req->offset, req->size,
					  region_index, region_offset);
}

static bool rk_mpp_job_is_rkvdec_perf_read(struct rk_mpp_job *job,
					   const struct mpp_request *req)
{
	return job->client_type == RK_MPP_DEVICE_RKVDEC &&
	       req->offset >= RK_MPP_RKVDEC_PERF_SEL_OFFSET;
}

static int rk_mpp_request_check_rkvdec_perf_span(const struct mpp_request *req)
{
	u32 max_size = RK_MPP_RKVDEC_PERF_SEL_NUM * sizeof(u32);
	u32 offset;

	if (!req->size)
		return 0;
	if (req->offset < RK_MPP_RKVDEC_PERF_SEL_OFFSET)
		return -EINVAL;
	if (req->offset % sizeof(u32) || req->size % sizeof(u32))
		return -EINVAL;

	offset = req->offset - RK_MPP_RKVDEC_PERF_SEL_OFFSET;
	if (offset > max_size || req->size > max_size - offset)
		return -ENOMEM;

	return 0;
}

static u32
rk_mpp_rkvenc2_watchdog_threshold(u32 watchdog, u32 resolution, u64 core_rate)
{
	u32 timeout_ms = RK_MPP_RKVENC_WATCHDOG_MAX_TIMEOUT_MS;
	u32 width8;
	u32 height8;
	u64 threshold;
	u64 pixels;
	u32 i;

	width8 = (resolution & RK_MPP_RKVENC_RESOLUTION_WIDTH8_MASK) + 1;
	height8 = ((resolution & RK_MPP_RKVENC_RESOLUTION_HEIGHT8_MASK) >> 16) + 1;
	pixels = (u64)width8 * height8 * 64;

	for (i = 0; i < ARRAY_SIZE(rk_mpp_rkvenc_timeout_table); i++) {
		if (pixels <= rk_mpp_rkvenc_timeout_table[i].pixels) {
			timeout_ms = rk_mpp_rkvenc_timeout_table[i].timeout_ms;
			break;
		}
	}

	threshold = timeout_ms * (core_rate / RK_MPP_RKVENC_WATCHDOG_SCALE_HZ);
	threshold = min_t(u64, threshold, RK_MPP_RKVENC_WATCHDOG_FRAME_MASK);

	return (watchdog & RK_MPP_RKVENC_WATCHDOG_SUBMODULE_MASK) |
	       (u32)threshold;
}

static u32 rk_mpp_rkvdec2_ccu_timeout_threshold(u32 width, u32 height,
						u32 bitdepth)
{
	u64 adjusted_width = width;
	u64 pixels;

	if (bitdepth > 8)
		adjusted_width = DIV_ROUND_UP_ULL((u64)width * bitdepth, 8);

	if (check_mul_overflow(adjusted_width, (u64)height, &pixels))
		return RK_MPP_RKVDEC_CCU_TIMEOUT_100MS;

	if (pixels < RK_MPP_RKVDEC_1080P_PIXELS)
		return RK_MPP_RKVDEC_CCU_TIMEOUT_20MS;
	if (pixels < RK_MPP_RKVDEC_4K_PIXELS)
		return RK_MPP_RKVDEC_CCU_TIMEOUT_50MS;

	return RK_MPP_RKVDEC_CCU_TIMEOUT_100MS;
}

static size_t
rk_mpp_rkvdec2_link_node_size(const struct rk_mpp_rkvdec2_link_info *info)
{
	return ALIGN(info->table_words * sizeof(u32),
		     RK_MPP_RKVDEC_LINK_NODE_ALIGN);
}

static bool rk_mpp_rkvdec2_link_irq_decode(u32 irq_val, u32 core_status,
					   u32 *irq_status)
{
	if (!(irq_val & RK_MPP_RKVDEC_LINK_IRQ_RAW))
		return false;

	*irq_status = core_status;

	return true;
}

static u32 rk_mpp_rkvdec2_link_irq_ack(u32 irq_val)
{
	return irq_val & ~RK_MPP_RKVDEC_LINK_IRQ_CLEAR_MASK;
}

static int
rk_mpp_rkvdec2_link_part_check(const struct rk_mpp_rkvdec2_link_part *part,
			       u32 table_words)
{
	if (part->table_word > table_words ||
	    part->word_count > table_words - part->table_word)
		return -EOVERFLOW;

	return 0;
}

static int
rk_mpp_rkvdec2_link_reg_part_check(const struct rk_mpp_rkvdec2_link_part *part,
				   u32 table_words, u32 reg_words)
{
	int ret;

	ret = rk_mpp_rkvdec2_link_part_check(part, table_words);
	if (ret)
		return ret;
	if (part->reg_word > reg_words ||
	    part->word_count > reg_words - part->reg_word)
		return -EINVAL;

	return 0;
}

static int
rk_mpp_rkvdec2_fill_link_table(const struct rk_mpp_reg_image *image,
			       const struct rk_mpp_rkvdec2_link_info *info,
			       u32 *table, dma_addr_t table_iova,
			       dma_addr_t next_iova)
{
	u32 i;
	int ret;

	if (!table)
		return -EINVAL;

	memset(table, 0, rk_mpp_rkvdec2_link_node_size(info));

	for (i = 0; i < info->write_part_count; i++) {
		const struct rk_mpp_rkvdec2_link_part *part =
			&info->write_parts[i];

		ret = rk_mpp_rkvdec2_link_reg_part_check(part,
							 info->table_words,
							 image->reg_words);
		if (ret)
			return ret;
		memcpy(&table[part->table_word], &image->regs[part->reg_word],
		       part->word_count * sizeof(u32));
	}

	for (i = 0; i < info->read_part_count; i++) {
		const struct rk_mpp_rkvdec2_link_part *part =
			&info->read_parts[i];

		ret = rk_mpp_rkvdec2_link_reg_part_check(part,
							 info->table_words,
							 image->reg_words);
		if (ret)
			return ret;
		memset(&table[part->table_word], 0,
		       part->word_count * sizeof(u32));
	}

	table[info->next_word] = lower_32_bits(next_iova);
	table[info->readback_word] = lower_32_bits(table_iova +
		info->read_parts[0].table_word * sizeof(u32));
	if (info->debug_word >= 0)
		table[info->debug_word] = table[info->readback_word];
	if (info->seg0_word >= 0)
		table[info->seg0_word] = lower_32_bits(table_iova +
			info->write_parts[0].table_word * sizeof(u32));
	if (info->seg1_word >= 0)
		table[info->seg1_word] = lower_32_bits(table_iova +
			info->write_parts[1].table_word * sizeof(u32));
	if (info->seg2_word >= 0)
		table[info->seg2_word] = lower_32_bits(table_iova +
			info->write_parts[2].table_word * sizeof(u32));

	return 0;
}

static int __maybe_unused
rk_mpp_rkvdec2_read_link_table(struct rk_mpp_reg_result *result,
			       const struct rk_mpp_reg_image *image,
			       const struct rk_mpp_rkvdec2_link_info *info,
			       const u32 *table, u32 irq_status)
{
	struct rk_mpp_reg_region *region = &result->regions[0];
	u32 i;
	int ret;

	if (!table || !region->regs || region->reg_words < image->reg_words)
		return -EINVAL;

	for (i = 0; i < info->read_part_count; i++) {
		const struct rk_mpp_rkvdec2_link_part *part =
			&info->read_parts[i];

		ret = rk_mpp_rkvdec2_link_reg_part_check(part,
							 info->table_words,
							 image->reg_words);
		if (ret)
			return ret;
		memcpy(&region->regs[part->reg_word], &table[part->table_word],
		       part->word_count * sizeof(u32));
	}

	if (image->reg_words <= RK_MPP_RKVDEC_LINK_STATUS_WORD)
		return -EINVAL;

	region->regs[RK_MPP_RKVDEC_LINK_STATUS_WORD] = irq_status;

	return 0;
}

static u32
rk_mpp_rkvdec2_link_table_irq_status(const struct rk_mpp_rkvdec2_link_info *info,
				     const u32 *table, u32 fallback)
{
	if (!table || info->irq_status_word >= info->table_words)
		return fallback;

	return table[info->irq_status_word] ?: fallback;
}

static int rk_mpp_rkvdec2_read_ccu_link_table(struct rk_mpp_job *job,
					      const struct rk_mpp_rkvdec2_link_info *info,
					      u32 fallback_irq_status)
{
	const struct rk_mpp_reg_image *image = rk_mpp_job_sealed_image(job);
	const u32 *table = rk_mpp_job_resources(job)->rkvdec_link_vaddr;
	u32 irq_status;

	if (IS_ERR(image))
		return PTR_ERR(image);

	irq_status =
		rk_mpp_rkvdec2_link_table_irq_status(info, table,
						     fallback_irq_status);

	return rk_mpp_rkvdec2_read_link_table(&job->reg_result, image, info, table,
					      irq_status);
}

static bool
rk_mpp_rkvdec2_ccu_job_error(const struct rk_mpp_job *job,
			     const struct rk_mpp_rkvdec2_link_info *info)
{
	const struct rk_mpp_reg_region *region = &job->reg_result.regions[0];

	if (!rk_mpp_job_resources(job)->rkvdec_ccu_started ||
	    region->reg_words <= RK_MPP_RKVDEC_LINK_STATUS_WORD)
		return false;

	return region->regs[RK_MPP_RKVDEC_LINK_STATUS_WORD] & info->err_mask;
}

static bool rk_mpp_rkvdec2_ccu_regs_ready(struct rk_mpp_hw *ccu);
static int rk_mpp_rkvdec2_ccu_core_mask(struct rk_mpp_service *srv,
					struct rk_mpp_hw *ccu,
					struct rk_mpp_hw *core,
					u32 *mask);
static bool
rk_mpp_rkvdec2_link_regs_ready(struct rk_mpp_hw *hw,
			       const struct rk_mpp_rkvdec2_link_info *info);
static bool rk_mpp_hw_reg_range_valid(struct rk_mpp_hw *hw, u32 region,
				      u32 offset, u32 size);
static int rk_mpp_hw_power_on(struct rk_mpp_hw *hw);
static void rk_mpp_hw_power_off(struct rk_mpp_hw *hw);

static u32 rk_mpp_cluster_power_lease_core_count(const struct rk_mpp_job *job)
{
	struct rk_mpp_cluster_power_lease *lease =
		READ_ONCE(rk_mpp_job_resources(job)->rkvdec_ccu_power_lease);

	return lease ? lease->power_lease_core_count : 0;
}

static bool
rk_mpp_rkvdec2_job_has_live_leases(const struct rk_mpp_job *job)
{
	return rk_mpp_job_resources(job)->rkvdec_ccu_started ||
	       rk_mpp_job_resources(job)->rkvdec_ccu_listed ||
	       rk_mpp_job_resources(job)->rkvdec_ccu_powered ||
	       READ_ONCE(rk_mpp_job_resources(job)->rkvdec_ccu_power_lease);
}

static struct rk_mpp_hw *
rk_mpp_cluster_power_lease_core(const struct rk_mpp_job *job, u32 index)
{
	struct rk_mpp_cluster_power_lease *lease =
		READ_ONCE(rk_mpp_job_resources(job)->rkvdec_ccu_power_lease);

	if (WARN_ON_ONCE(!lease || index >= lease->power_lease_core_count))
		return NULL;

	return lease->power_lease_cores[index];
}

static int rk_mpp_cluster_publish_register_leases(struct rk_mpp_job *job)
{
	u32 count = rk_mpp_cluster_power_lease_core_count(job);
	u32 i;
	int ret;

	if (!count)
		return -ENODEV;

	for (i = 0; i < count; i++) {
		struct rk_mpp_hw *hw = rk_mpp_cluster_power_lease_core(job, i);

		if (!hw) {
			ret = -ENODEV;
			goto err_invalidate;
		}
		ret = rk_mpp_hw_publish_register_lease(hw, 0);
		if (ret)
			goto err_invalidate;
	}

	return 0;

err_invalidate:
	while (i--) {
		struct rk_mpp_hw *hw =
			rk_mpp_cluster_power_lease_core(job, i);

		rk_mpp_hw_invalidate_register_lease(hw, 0);
	}

	return ret;
}

static int rk_mpp_rkvdec2_acquire_ccu_power(struct rk_mpp_job *job,
					    struct rk_mpp_hw *ccu,
					    bool *acquired_now)
{
	int ret;

	if (acquired_now)
		*acquired_now = false;
	if (rk_mpp_job_resources(job)->rkvdec_ccu_powered)
		return 0;

	ret = rk_mpp_hw_power_on(ccu);
	if (ret)
		return ret;
	rk_mpp_job_resources(job)->rkvdec_ccu_powered = true;
	if (acquired_now)
		*acquired_now = true;

	return 0;
}

static void rk_mpp_rkvdec2_release_ccu_power(struct rk_mpp_job *job,
					     struct rk_mpp_hw *ccu)
{
	if (!rk_mpp_job_resources(job)->rkvdec_ccu_powered)
		return;
	if (ccu)
		rk_mpp_hw_power_off(ccu);
	rk_mpp_job_resources(job)->rkvdec_ccu_powered = false;
}

static void
rk_mpp_cluster_power_lease_put(struct rk_mpp_cluster_power_lease *lease)
{
	u32 i;

	if (!lease || !refcount_dec_and_test(&lease->power_lease_refs))
		return;

	for (i = 0; i < lease->power_lease_core_count; i++) {
		struct rk_mpp_hw *hw = lease->power_lease_cores[i];

		rk_mpp_hw_power_off(hw);
		rk_mpp_hw_put(hw);
	}
	kfree(lease);
}

static void rk_mpp_cluster_power_lease_release(struct rk_mpp_job *job)
{
	struct rk_mpp_cluster_power_lease *lease;

	lease = xchg(&rk_mpp_job_resources(job)->rkvdec_ccu_power_lease, NULL);
	rk_mpp_cluster_power_lease_put(lease);
}

static bool
rk_mpp_cluster_power_lease_move(struct rk_mpp_job *from,
				struct rk_mpp_job *to)
{
	struct rk_mpp_cluster_power_lease *lease;

	if (!from || !to || from == to)
		return false;
	lease = READ_ONCE(rk_mpp_job_resources(from)->rkvdec_ccu_power_lease);
	if (!lease || READ_ONCE(rk_mpp_job_resources(to)->rkvdec_ccu_power_lease))
		return false;

	if (WARN_ON_ONCE(!refcount_inc_not_zero(&lease->power_lease_refs)))
		return false;

	WRITE_ONCE(rk_mpp_job_resources(to)->rkvdec_ccu_power_lease, lease);
	WRITE_ONCE(rk_mpp_job_resources(from)->rkvdec_ccu_power_lease, NULL);
	refcount_dec(&lease->power_lease_refs);

	return true;
}

static int rk_mpp_cluster_power_lease_acquire(struct rk_mpp_job *job,
					      u32 core_mask)
{
	struct rk_mpp_cluster_power_lease *lease;
	struct rk_mpp_hw *cores[RK_MPP_RKVDEC_MAX_CCU_CORES];
	struct rk_mpp_service *srv = job->session->srv;
	struct rk_mpp_hw *ccu = rk_mpp_job_resources(job)->rkvdec_ccu;
	struct rk_mpp_cluster *cluster;
	struct rk_mpp_hw *hw;
	u32 count = 0;
	u32 i;
	int ret;

	if (!srv || !ccu || !ccu->dev)
		return 0;
	if (READ_ONCE(rk_mpp_job_resources(job)->rkvdec_ccu_power_lease))
		return 0;

	cluster = READ_ONCE(ccu->cluster);
	if (!cluster || READ_ONCE(job->current_activation->selected_hw->cluster) != cluster)
		return -EXDEV;

	mutex_lock(&srv->hw_lock);
	list_for_each_entry(hw, &srv->hw_list, link) {
		if (!rk_mpp_hw_usable(hw) ||
		    hw->ccu_node != ccu->dev->of_node ||
		    hw->iommu_domain != job->current_activation->selected_hw->iommu_domain ||
		    (hw->core_mask & core_mask) != hw->core_mask)
			continue;
		if (count >= ARRAY_SIZE(cores)) {
			ret = -EOPNOTSUPP;
			goto err_put_locked;
		}
		if (READ_ONCE(hw->cluster) != cluster) {
			ret = -EXDEV;
			goto err_put_locked;
		}
		rk_mpp_hw_get(hw);
		cores[count++] = hw;
	}
	mutex_unlock(&srv->hw_lock);
	if (!count)
		return 0;

	lease = kzalloc(struct_size(lease, power_lease_cores, count), GFP_KERNEL);
	if (!lease) {
		ret = -ENOMEM;
		goto err_put;
	}
	refcount_set(&lease->power_lease_refs, 1);
	lease->power_lease_cluster = cluster;

	/*
	 * Hold a chain-owned power reference for every work-mask core, including
	 * the submitter.  Its per-job reference is released at completion, while
	 * this refcounted lease follows the remaining HARD-CCU chain.
	 */
	for (i = 0; i < count; i++) {
		ret = rk_mpp_hw_power_on(cores[i]);
		if (ret)
			goto err_power_off;
		lease->power_lease_cores[i] = cores[i];
		lease->power_lease_core_count++;
	}
	WRITE_ONCE(rk_mpp_job_resources(job)->rkvdec_ccu_power_lease, lease);

	return 0;

err_power_off:
	i = lease->power_lease_core_count;
	while (i--) {
		rk_mpp_hw_power_off(lease->power_lease_cores[i]);
		rk_mpp_hw_put(lease->power_lease_cores[i]);
	}
	for (i = lease->power_lease_core_count; i < count; i++)
		rk_mpp_hw_put(cores[i]);
	kfree(lease);
	return ret;

err_put:
	while (count--)
		rk_mpp_hw_put(cores[count]);
	return ret;

err_put_locked:
	while (count--)
		rk_mpp_hw_put(cores[count]);
	mutex_unlock(&srv->hw_lock);
	return ret;
}

static void rk_mpp_rkvdec2_fix_core_rcb_regs(struct rk_mpp_hw *hw)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	void __iomem *link;
	dma_addr_t rcb_iova;
	u32 rcb_offset = 0;
	u32 irq_val;
	u32 i;

	if (!hw || !hw->rcb_size || !hw->rcb_count ||
	    !rk_mpp_rkvdec2_link_regs_ready(hw, info))
		return;

	link = hw->regs[RK_MPP_RKVDEC_LINK_REGION];
	irq_val = readl_relaxed(link + info->irq_base);
	if (irq_val & RK_MPP_RKVDEC_LINK_FIX_RCB)
		return;

	for (i = 0; i < hw->rcb_count; i++) {
		const struct rk_mpp_rcb_desc *desc = &hw->rcb_descs[i];
		u32 reg_offset;
		u32 next_offset;

		if (check_add_overflow(rcb_offset, desc->size,
				       &next_offset) ||
		    next_offset > hw->rcb_size)
			return;
		if (check_mul_overflow(desc->index, (u32)sizeof(u32),
				       &reg_offset) ||
		    !rk_mpp_hw_reg_range_valid(hw, 0, reg_offset,
					       sizeof(u32)))
			return;
		if (check_add_overflow(hw->rcb_iova,
				       (dma_addr_t)rcb_offset, &rcb_iova))
			return;

		writel_relaxed(lower_32_bits(rcb_iova),
			       hw->regs[0] + reg_offset);
		rcb_offset = next_offset;
	}

	irq_val = readl_relaxed(link + info->irq_base);
	irq_val |= RK_MPP_RKVDEC_LINK_FIX_RCB;
	writel_relaxed(irq_val, link + info->irq_base);
}

static int rk_mpp_rkvdec2_configure_cache(struct rk_mpp_hw *hw)
{
	static const u32 cache_size_bases[] = {
		RK_MPP_RKVDEC_CACHE0_SIZE_BASE,
		RK_MPP_RKVDEC_CACHE1_SIZE_BASE,
		RK_MPP_RKVDEC_CACHE2_SIZE_BASE,
	};
	static const u32 cache_clear_bases[] = {
		RK_MPP_RKVDEC_CLR_CACHE0_BASE,
		RK_MPP_RKVDEC_CLR_CACHE1_BASE,
		RK_MPP_RKVDEC_CLR_CACHE2_BASE,
	};
	u32 i;

	if (!hw || !hw->regs[0] ||
	    !rk_mpp_hw_reg_range_valid(hw, 0,
				       RK_MPP_RKVDEC_MAX_READS_BASE,
				       sizeof(u32)))
		return -ENODEV;

	for (i = 0; i < ARRAY_SIZE(cache_size_bases); i++) {
		if (!rk_mpp_hw_reg_range_valid(hw, 0, cache_size_bases[i],
					       sizeof(u32)) ||
		    !rk_mpp_hw_reg_range_valid(hw, 0, cache_clear_bases[i],
					       sizeof(u32)))
			return -ENODEV;
	}

	rk_mpp_hw_assert_powered(hw);
	for (i = 0; i < ARRAY_SIZE(cache_size_bases); i++)
		writel_relaxed(RK_MPP_RKVDEC_CACHE_CFG,
			       hw->regs[0] + cache_size_bases[i]);
	for (i = 0; i < ARRAY_SIZE(cache_clear_bases); i++)
		writel_relaxed(1, hw->regs[0] + cache_clear_bases[i]);
	writel_relaxed(RK_MPP_RKVDEC_MAX_READS,
		       hw->regs[0] + RK_MPP_RKVDEC_MAX_READS_BASE);

	return 0;
}

static void rk_mpp_rkvdec2_prepare_core_for_ccu(struct rk_mpp_hw *hw)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	void __iomem *link;
	u32 irq_val;

	if (!rk_mpp_rkvdec2_link_regs_ready(hw, info))
		return;

	rk_mpp_rkvdec2_fix_core_rcb_regs(hw);

	link = hw->regs[RK_MPP_RKVDEC_LINK_REGION];
	irq_val = readl_relaxed(link + info->irq_base);
	irq_val |= RK_MPP_RKVDEC_LINK_CCU_WORK_MODE;
	writel_relaxed(irq_val, link + info->irq_base);
}

static dma_addr_t rk_mpp_rkvdec2_next_unused_link_iova(struct rk_mpp_hw *hw)
{
	unsigned long index;

	if (!hw->rkvdec_link_used || !hw->rkvdec_link_capacity)
		return 0;

	index = find_first_zero_bit(hw->rkvdec_link_used,
				    hw->rkvdec_link_capacity);
	if (index >= hw->rkvdec_link_capacity)
		return 0;

	return hw->rkvdec_link_iova + index * hw->rkvdec_link_node_size;
}

static void
rk_mpp_cluster_relink_ccu_tables_locked(struct rk_mpp_cluster *cluster,
					struct rk_mpp_hw *ccu)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_job *job;

	WARN_ON_ONCE(rk_mpp_cluster_validate_ccu(cluster, ccu));

	list_for_each_entry(job, &ccu->rkvdec_ccu_jobs, rkvdec_ccu_node) {
		struct rk_mpp_job *next;
		struct rk_mpp_hw *hw = job->current_activation->selected_hw;
		dma_addr_t next_iova;
		u32 *table = rk_mpp_job_resources(job)->rkvdec_link_vaddr;

		if (!table)
			continue;

		if (list_is_last(&job->rkvdec_ccu_node,
				 &ccu->rkvdec_ccu_jobs)) {
			next_iova = rk_mpp_rkvdec2_next_unused_link_iova(hw);
		} else {
			next = list_next_entry(job, rkvdec_ccu_node);
			next_iova = rk_mpp_job_resources(next)->rkvdec_link_iova;
		}

		table[info->next_word] = lower_32_bits(next_iova);
	}
}

static bool rk_mpp_cluster_ccu_has_jobs(struct rk_mpp_cluster *cluster,
					struct rk_mpp_hw *ccu)
{
	unsigned long flags;
	bool has_jobs;

	if (WARN_ON_ONCE(rk_mpp_cluster_validate_ccu(cluster, ccu)))
		return false;

	spin_lock_irqsave(&ccu->lock, flags);
	has_jobs = !list_empty(&ccu->rkvdec_ccu_jobs);
	spin_unlock_irqrestore(&ccu->lock, flags);

	return has_jobs;
}

static bool
rk_mpp_rkvdec2_ccu_job_done(const struct rk_mpp_job *job,
			    const struct rk_mpp_rkvdec2_link_info *info)
{
	const u32 *table;
	u32 status;

	if (!job || !info)
		return false;
	table = rk_mpp_job_resources(job)->rkvdec_link_vaddr;
	if (!table || info->irq_status_word >= info->table_words)
		return false;

	status = READ_ONCE(table[info->irq_status_word]);
	if (status)
		dma_rmb();

	return status;
}

static u32
rk_mpp_cluster_relink_unfinished_locked(struct rk_mpp_cluster *cluster,
					struct rk_mpp_hw *ccu)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_job *job;
	struct rk_mpp_job *prev = NULL;
	u32 count = 0;

	WARN_ON_ONCE(rk_mpp_cluster_validate_ccu(cluster, ccu));

	list_for_each_entry(job, &ccu->rkvdec_ccu_jobs, rkvdec_ccu_node) {
		u32 *table = rk_mpp_job_resources(job)->rkvdec_link_vaddr;

		if (!table || rk_mpp_rkvdec2_ccu_job_done(job, info))
			continue;

		if (prev) {
			u32 *prev_table = rk_mpp_job_resources(prev)->rkvdec_link_vaddr;

			prev_table[info->next_word] =
				lower_32_bits(rk_mpp_job_resources(job)->rkvdec_link_iova);
		}
		prev = job;
		count++;
	}

	if (prev) {
		u32 *table = rk_mpp_job_resources(prev)->rkvdec_link_vaddr;
		struct rk_mpp_hw *hw = prev->current_activation->selected_hw;
		dma_addr_t next_iova = hw ?
			rk_mpp_rkvdec2_next_unused_link_iova(hw) : 0;

		table[info->next_word] = lower_32_bits(next_iova);
	}

	return count;
}

static u32
rk_mpp_cluster_prepare_resend_chain(struct rk_mpp_cluster *cluster,
				    struct rk_mpp_hw *ccu)
{
	unsigned long flags;
	u32 count;

	if (WARN_ON_ONCE(rk_mpp_cluster_validate_ccu(cluster, ccu)))
		return 0;

	spin_lock_irqsave(&ccu->lock, flags);
	count = rk_mpp_cluster_relink_unfinished_locked(cluster, ccu);
	spin_unlock_irqrestore(&ccu->lock, flags);

	return count;
}

static int
rk_mpp_cluster_collect_unfinished_jobs(struct rk_mpp_cluster *cluster,
				       struct rk_mpp_hw *ccu,
				       struct rk_mpp_job ***jobs_out,
				       u32 *count_out)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_job **jobs;
	struct rk_mpp_job *job;
	unsigned long flags;
	u32 count = 0;
	u32 i = 0;

	*jobs_out = NULL;
	*count_out = 0;

	if (rk_mpp_cluster_validate_ccu(cluster, ccu))
		return -EXDEV;

	spin_lock_irqsave(&ccu->lock, flags);
	list_for_each_entry(job, &ccu->rkvdec_ccu_jobs, rkvdec_ccu_node) {
		if (!rk_mpp_rkvdec2_ccu_job_done(job, info))
			count++;
	}
	spin_unlock_irqrestore(&ccu->lock, flags);
	if (!count)
		return 0;

	jobs = kcalloc(count, sizeof(*jobs), GFP_KERNEL);
	if (!jobs)
		return -ENOMEM;

	spin_lock_irqsave(&ccu->lock, flags);
	list_for_each_entry(job, &ccu->rkvdec_ccu_jobs, rkvdec_ccu_node) {
		if (rk_mpp_rkvdec2_ccu_job_done(job, info))
			continue;
		if (i >= count)
			break;
		rk_mpp_job_get(job);
		jobs[i++] = job;
	}
	spin_unlock_irqrestore(&ccu->lock, flags);

	if (!i) {
		kfree(jobs);
		return 0;
	}

	*jobs_out = jobs;
	*count_out = i;

	return 0;
}

static int rk_mpp_cluster_add_ccu_job(struct rk_mpp_cluster *cluster,
				      struct rk_mpp_job *job)
{
	struct rk_mpp_hw *ccu = rk_mpp_job_resources(job)->rkvdec_ccu;
	unsigned long flags;
	int ret;

	ret = rk_mpp_cluster_validate_job(cluster, job);
	if (ret)
		return ret;
	if (rk_mpp_job_resources(job)->rkvdec_ccu_listed)
		return 0;

	spin_lock_irqsave(&ccu->lock, flags);
	list_add_tail(&job->rkvdec_ccu_node, &ccu->rkvdec_ccu_jobs);
	rk_mpp_job_resources(job)->rkvdec_ccu_listed = true;
	rk_mpp_cluster_relink_ccu_tables_locked(cluster, ccu);
	spin_unlock_irqrestore(&ccu->lock, flags);

	return 0;
}

static bool
rk_mpp_cluster_remove_ccu_job(struct rk_mpp_cluster *cluster,
			      struct rk_mpp_job *job,
			      struct rk_mpp_hw *ccu)
{
	unsigned long flags;
	bool empty = true;

	if (!ccu || !rk_mpp_job_resources(job)->rkvdec_ccu_listed)
		return true;
	WARN_ON_ONCE(rk_mpp_cluster_validate_ccu(cluster, ccu));
	WARN_ON_ONCE(!job->current_activation->selected_hw ||
		     READ_ONCE(job->current_activation->selected_hw->cluster) != cluster);

	spin_lock_irqsave(&ccu->lock, flags);
	list_del_init(&job->rkvdec_ccu_node);
	rk_mpp_job_resources(job)->rkvdec_ccu_listed = false;
	empty = list_empty(&ccu->rkvdec_ccu_jobs);
	if (!empty)
		rk_mpp_cluster_relink_ccu_tables_locked(cluster, ccu);
	spin_unlock_irqrestore(&ccu->lock, flags);

	return empty;
}

static void
rk_mpp_cluster_transfer_power_lease(struct rk_mpp_cluster *cluster,
				    struct rk_mpp_job *from,
				    struct rk_mpp_hw *ccu)
{
	struct rk_mpp_cluster_power_lease *lease;
	struct rk_mpp_job *to;
	unsigned long flags;

	if (!ccu || !rk_mpp_cluster_power_lease_core_count(from))
		return;
	lease = READ_ONCE(rk_mpp_job_resources(from)->rkvdec_ccu_power_lease);
	WARN_ON_ONCE(rk_mpp_cluster_validate_ccu(cluster, ccu));
	WARN_ON_ONCE(!lease || lease->power_lease_cluster != cluster);

	spin_lock_irqsave(&ccu->lock, flags);
	to = list_first_entry_or_null(&ccu->rkvdec_ccu_jobs,
				      struct rk_mpp_job, rkvdec_ccu_node);
	if (to)
		rk_mpp_cluster_power_lease_move(from, to);
	spin_unlock_irqrestore(&ccu->lock, flags);
}

static struct rk_mpp_job *
rk_mpp_cluster_first_done_job(struct rk_mpp_cluster *cluster,
			      struct rk_mpp_hw *ccu)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_job *job;
	unsigned long flags;

	if (WARN_ON_ONCE(rk_mpp_cluster_validate_ccu(cluster, ccu)))
		return NULL;

	spin_lock_irqsave(&ccu->lock, flags);
	list_for_each_entry(job, &ccu->rkvdec_ccu_jobs, rkvdec_ccu_node) {
		if (rk_mpp_rkvdec2_ccu_job_done(job, info)) {
			rk_mpp_job_get(job);
			spin_unlock_irqrestore(&ccu->lock, flags);
			return job;
		}
	}
	spin_unlock_irqrestore(&ccu->lock, flags);

	return NULL;
}

static u32 rk_mpp_rkvdec2_ccu_link_mode(struct rk_mpp_job *job, bool add_mode)
{
	u32 link_mode = rk_mpp_job_resources(job)->rkvdec_ccu_link_mode;

	if (add_mode)
		link_mode |= RK_MPP_RKVDEC_CCU_ADD_MODE;

	return link_mode;
}

static void rk_mpp_rkvdec2_release_link_table(struct rk_mpp_job *job)
{
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	struct rk_mpp_hw *ccu = rk_mpp_job_resources(job)->rkvdec_ccu;
	struct rk_mpp_cluster *cluster = ccu ? READ_ONCE(ccu->cluster) : NULL;
	unsigned long flags;
	bool ccu_empty = true;

	rk_mpp_job_resources(job)->rkvdec_ccu = NULL;

	if (rk_mpp_job_resources(job)->rkvdec_ccu_started && ccu) {
		mutex_lock(&ccu->run_lock);
		ccu_empty = rk_mpp_cluster_remove_ccu_job(cluster, job, ccu);
		if (!ccu_empty)
			rk_mpp_cluster_transfer_power_lease(cluster, job, ccu);
		/*
		 * A terminally isolated coordinator has already had its
		 * clocks and runtime-PM references drained, so its register
		 * window is no longer accessible -- and it is already stopped,
		 * which is exactly what this write would assert.  Mirror the
		 * guard rk_mpp_rkvdec2_force_stop_ccu() applies before its own
		 * MMIO.  power_count is defence in depth: every job that sets
		 * rkvdec_ccu_started holds a coordinator power reference until
		 * after this point.
		 */
		if (ccu_empty && !READ_ONCE(ccu->terminally_stopped) &&
		    !READ_ONCE(ccu->terminal_power_drained) &&
		    atomic_read(&ccu->power_count) > 0 &&
		    rk_mpp_rkvdec2_ccu_regs_ready(ccu))
			writel_relaxed(0,
				       ccu->regs[0] +
				       RK_MPP_RKVDEC_CCU_WORK_BASE);
		mutex_unlock(&ccu->run_lock);
	} else {
		rk_mpp_cluster_remove_ccu_job(cluster, job, ccu);
	}

	rk_mpp_rkvdec2_release_ccu_power(job, ccu);
	rk_mpp_cluster_power_lease_release(job);

	/*
	 * Only return the node to the pool.  The coordinator running list
	 * owns every DMA chain rewrite: a per-core rewrite here would race
	 * rk_mpp_cluster_relink_ccu_tables_locked() on the same next-table
	 * words and could point a running cross-core chain at an unused
	 * node, silently dropping the queued jobs behind it.
	 */
	if (rk_mpp_job_resources(job)->rkvdec_link_active && hw &&
	    hw->rkvdec_link_used) {
		spin_lock_irqsave(&hw->lock, flags);
		if (rk_mpp_job_resources(job)->rkvdec_link_index <
		    hw->rkvdec_link_capacity)
			clear_bit(rk_mpp_job_resources(job)->rkvdec_link_index,
				  hw->rkvdec_link_used);
		spin_unlock_irqrestore(&hw->lock, flags);
	}

	rk_mpp_job_resources(job)->rkvdec_link_vaddr = NULL;
	rk_mpp_job_resources(job)->rkvdec_link_iova = 0;
	rk_mpp_job_resources(job)->rkvdec_link_index = 0;
	rk_mpp_job_resources(job)->rkvdec_link_active = false;
	rk_mpp_job_resources(job)->rkvdec_ccu_listed = false;
	rk_mpp_job_resources(job)->rkvdec_ccu_core_work = 0;
	rk_mpp_job_resources(job)->rkvdec_ccu_cfg_addr = 0;
	rk_mpp_job_resources(job)->rkvdec_ccu_link_mode = 0;
	rk_mpp_job_resources(job)->rkvdec_ccu_ctrl = 0;
	rk_mpp_job_resources(job)->rkvdec_ccu_work = 0;
	rk_mpp_job_resources(job)->rkvdec_ccu_cfg_done = 0;
	rk_mpp_job_resources(job)->rkvdec_ccu_desc_valid = false;
	rk_mpp_job_resources(job)->rkvdec_ccu_started = false;

	rk_mpp_hw_put(ccu);
}

static int rk_mpp_rkvdec2_reserve_link_table(struct rk_mpp_job *job)
{
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	unsigned long flags;
	unsigned long index;

	if (!hw || !hw->rkvdec_link_vaddr || !hw->rkvdec_link_used ||
	    !hw->rkvdec_link_capacity)
		return -EOPNOTSUPP;
	if (rk_mpp_job_resources(job)->rkvdec_link_active)
		return 0;
	if (rk_mpp_rkvdec2_hard_ccu_enabled(hw) &&
	    !rk_mpp_job_resources(job)->rkvdec_ccu) {
		rk_mpp_job_resources(job)->rkvdec_ccu =
			rk_mpp_hw_get_ccu_for_core(job->session->srv, hw);
		if (!rk_mpp_job_resources(job)->rkvdec_ccu)
			return -ENODEV;
	}

	spin_lock_irqsave(&hw->lock, flags);
	index = find_first_zero_bit(hw->rkvdec_link_used,
				    hw->rkvdec_link_capacity);
	if (index < hw->rkvdec_link_capacity &&
	    find_next_zero_bit(hw->rkvdec_link_used,
			       hw->rkvdec_link_capacity, index + 1) <
			       hw->rkvdec_link_capacity)
		set_bit(index, hw->rkvdec_link_used);
	else
		index = hw->rkvdec_link_capacity;
	spin_unlock_irqrestore(&hw->lock, flags);

	if (index >= hw->rkvdec_link_capacity) {
		rk_mpp_rkvdec2_release_link_table(job);
		return -ENOSPC;
	}

	rk_mpp_job_resources(job)->rkvdec_link_index = index;
	rk_mpp_job_resources(job)->rkvdec_link_vaddr = (u8 *)hw->rkvdec_link_vaddr +
		index * hw->rkvdec_link_node_size;
	rk_mpp_job_resources(job)->rkvdec_link_iova = hw->rkvdec_link_iova +
		index * hw->rkvdec_link_node_size;
	rk_mpp_job_resources(job)->rkvdec_link_active = true;

	return 0;
}

static int rk_mpp_rkvdec2_fill_ccu_descriptor(struct rk_mpp_job *job,
					      u32 core_work)
{
	if (!rk_mpp_job_resources(job)->rkvdec_link_active ||
	    !rk_mpp_job_resources(job)->rkvdec_ccu)
		return -EINVAL;
	if (!core_work)
		return -EINVAL;

	rk_mpp_job_resources(job)->rkvdec_ccu_core_work = core_work;
	rk_mpp_job_resources(job)->rkvdec_ccu_cfg_addr =
		lower_32_bits(rk_mpp_job_resources(job)->rkvdec_link_iova);
	rk_mpp_job_resources(job)->rkvdec_ccu_link_mode = RK_MPP_RKVDEC_LINK_ADD_CFG_NUM;
	rk_mpp_job_resources(job)->rkvdec_ccu_ctrl = RK_MPP_RKVDEC_CCU_AUTOGATE;
	rk_mpp_job_resources(job)->rkvdec_ccu_work = RK_MPP_RKVDEC_CCU_WORK_EN;
	rk_mpp_job_resources(job)->rkvdec_ccu_cfg_done = RK_MPP_RKVDEC_CCU_CFG_DONE;
	rk_mpp_job_resources(job)->rkvdec_ccu_desc_valid = true;

	return 0;
}

static void
rk_mpp_rkvdec2_write_ccu_doorbell(struct rk_mpp_job *job,
				  void __iomem *regs)
{
	/* Fault routing must see the software owner before hardware can fault. */
	WRITE_ONCE(rk_mpp_job_resources(job)->rkvdec_ccu_started, true);
	/* Ensure descriptor and ownership writes land before CFG_DONE starts it. */
	wmb();
	writel(rk_mpp_job_resources(job)->rkvdec_ccu_cfg_done,
	       regs + RK_MPP_RKVDEC_CCU_CFG_DONE_BASE);
}

static int
rk_mpp_cluster_publish_ccu_job(struct rk_mpp_cluster *cluster,
			       struct rk_mpp_job *job, void __iomem *regs)
{
	const struct rk_mpp_reg_image *image = rk_mpp_job_sealed_image(job);
	int ret;

	lockdep_assert_held(&job->current_activation->selected_hw->run_lock);
	lockdep_assert_held(&rk_mpp_job_resources(job)->rkvdec_ccu->run_lock);
	if (IS_ERR(image))
		return PTR_ERR(image);

	ret = rk_mpp_cluster_add_ccu_job(cluster, job);
	if (ret)
		return ret;
	rk_mpp_hw_schedule_timeout(job->current_activation->selected_hw);
	rk_mpp_rkvdec2_write_ccu_doorbell(job, regs);

	return 0;
}

static int rk_mpp_rkvdec2_prepare_ccu_descriptor(struct rk_mpp_job *job)
{
	u32 core_work;
	int ret;

	if (!rk_mpp_job_resources(job)->rkvdec_ccu)
		return 0;
	if (!rk_mpp_rkvdec2_ccu_regs_ready(rk_mpp_job_resources(job)->rkvdec_ccu))
		return -EOPNOTSUPP;

	ret = rk_mpp_rkvdec2_ccu_core_mask(job->session->srv,
					   rk_mpp_job_resources(job)->rkvdec_ccu,
					   job->current_activation->selected_hw,
					   &core_work);
	if (ret)
		return ret;
	if (!core_work)
		core_work = job->current_activation->selected_hw ?
			job->current_activation->selected_hw->core_mask : 0;
	if (!core_work)
		return -ENODEV;

	return rk_mpp_rkvdec2_fill_ccu_descriptor(job, core_work);
}

static int rk_mpp_rkvdec2_stage_link_table(struct rk_mpp_job *job)
{
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	dma_addr_t next_iova;
	unsigned long flags;
	int ret;

	ret = rk_mpp_rkvdec2_reserve_link_table(job);
	if (ret == -EOPNOTSUPP)
		return ret;
	if (ret) {
		dev_dbg(hw->dev, "failed to reserve rkvdec link table: %d\n", ret);
		return ret;
	}

	/*
	 * Prelink the staged table to an unused node so it never names an
	 * active sibling table.  This value is advisory: the coordinator
	 * relink rewrites it when the job enters the running chain, and
	 * reservation always keeps one spare node, so it cannot be zero.
	 */
	spin_lock_irqsave(&hw->lock, flags);
	next_iova = rk_mpp_rkvdec2_next_unused_link_iova(hw);
	spin_unlock_irqrestore(&hw->lock, flags);
	ret = rk_mpp_rkvdec2_fill_link_table(&job->reg_builder.image,
					     &rk_mpp_rkvdec2_vdpu381_link_info,
					     rk_mpp_job_resources(job)->rkvdec_link_vaddr,
					     rk_mpp_job_resources(job)->rkvdec_link_iova,
					     next_iova);
	if (ret) {
		dev_dbg(hw->dev, "failed to stage rkvdec link table: %d\n", ret);
		rk_mpp_rkvdec2_release_link_table(job);
		return ret;
	}

	ret = rk_mpp_rkvdec2_prepare_ccu_descriptor(job);
	if (ret) {
		dev_dbg(hw->dev, "failed to prepare rkvdec ccu descriptor: %d\n",
			ret);
		rk_mpp_rkvdec2_release_link_table(job);
		return ret;
	}

	return 0;
}

static int rk_mpp_poll_irq_check_size(s32 count_max, u32 req_size)
{
	size_t slice_bytes;
	size_t needed;

	if (req_size < sizeof(struct rk_mpp_rkvenc_poll_slice_cfg))
		return -EINVAL;
	if (count_max <= 0)
		return -EINVAL;
	if (check_mul_overflow((size_t)count_max, sizeof(u32),
			       &slice_bytes) ||
	    check_add_overflow(sizeof(struct rk_mpp_rkvenc_poll_slice_cfg),
			       slice_bytes, &needed) ||
	    req_size < needed)
		return -EINVAL;

	return 0;
}

#if IS_ENABLED(CONFIG_ROCKCHIP_MPP_REWRITE_KUNIT_TEST)
static bool rk_mpp_hw_active_retry_ready(struct rk_mpp_hw *hw,
					 struct rk_mpp_job *job,
					 struct rk_mpp_activation *old);
static bool
rk_mpp_hw_commit_active_retry(struct rk_mpp_hw *hw,
			      struct rk_mpp_job *job,
			      struct rk_mpp_activation *old,
			      struct rk_mpp_activation *successor,
			      const struct rk_mpp_cluster_recovery_result *group,
			      struct rk_mpp_activation_retry_token *token);
static bool
rk_mpp_activation_finish_retry(struct rk_mpp_hw *hw,
			       struct rk_mpp_activation_retry_token *token,
			       int status,
			       const struct rk_mpp_cluster_recovery_result *core);
static bool
rk_mpp_activation_finish_retry_locked(struct rk_mpp_hw *hw,
				      struct rk_mpp_activation_retry_token *token,
				      int status,
				      const struct rk_mpp_cluster_recovery_result *core);
static void rk_mpp_job_release_activation_storage(struct rk_mpp_job *job);
static bool
rk_mpp_hw_take_active_if_generation(struct rk_mpp_hw *hw,
				    const struct rk_mpp_activation_ref *match,
				    u32 *irq_status,
				    struct rk_mpp_activation_claim_token *token);
static bool
rk_mpp_activation_finish_terminal(struct rk_mpp_hw *hw,
				  struct rk_mpp_hw *ccu,
				  struct rk_mpp_activation_claim_token *token,
				  int core_status,
				  const struct rk_mpp_cluster_recovery_result *core,
				  int group_status,
				  const struct rk_mpp_cluster_recovery_result *group);
static bool
rk_mpp_activation_finish_observed_terminal(struct rk_mpp_hw *hw,
					   struct rk_mpp_hw *ccu,
					   struct rk_mpp_activation_claim_token *token,
					   enum rk_mpp_activation_terminal_observation observation,
					   u32 hw_status,
					   bool bus_idle_checked,
					   int bus_idle_status);
static bool
rk_mpp_hw_restore_or_quarantine(struct rk_mpp_hw *hw,
				struct rk_mpp_hw *ccu,
				struct rk_mpp_activation_claim_token *token,
				bool force_iommu_fault, int quarantine_error,
				int core_status,
				const struct rk_mpp_cluster_recovery_result *core,
				int group_status,
				const struct rk_mpp_cluster_recovery_result *group);
static bool rk_mpp_hw_has_quarantined_activation(struct rk_mpp_hw *hw);
static bool rk_mpp_hw_job_is_quarantined(struct rk_mpp_hw *hw,
					 const struct rk_mpp_job *job);
static bool
rk_mpp_activation_claim_put(struct rk_mpp_activation_claim_token *token);
static u32 rk_mpp_rkvenc2_advance_bs_write(u32 write, u32 top, u32 bottom);
static bool rk_mpp_rkvenc2_irq_needs_reset(u32 irq_status);
static u32 rk_mpp_rkvdec2_decoded_length(u32 dec_get, u32 stream_addr);
static struct rk_mpp_job *
rk_mpp_scheduler_take_job(struct rk_mpp_service *srv);
static bool
rk_mpp_activation_finalize_result(struct rk_mpp_job *job, int result,
				  int *final_result);
static bool rk_mpp_job_complete(struct rk_mpp_job *job, int result);
static int rk_mpp_hw_refresh_iommu(struct rk_mpp_hw *hw,
				   struct rk_mpp_job *job, bool core_reset);
static bool rk_mpp_job_rkvdec_rcb_enabled(struct rk_mpp_job *job);
static int rk_mpp_cluster_arm_soft_ccu(struct rk_mpp_job *job);
static int rk_mpp_rkvenc2_dchs_patch(struct rk_mpp_job *job);
static void rk_mpp_rkvenc2_dchs_release(struct rk_mpp_job *job);
static int rk_mpp_switch_session(struct rk_mpp_session **session,
				 struct fd *held_fd,
				 const struct rk_mpp_msg_v1 *msg,
				 bool *skip_group);
static bool
rk_mpp_is_batch_server_wait_ioctl(void __user *msg_base,
				  const struct rk_mpp_msg_v1 *first);
static int rk_mpp_collect_msgs(struct rk_mpp_session *session,
			       unsigned int cmd, void __user *arg);
static bool rk_mpp_cmd_restart_unsafe(u32 cmd);
static bool rk_mpp_rkvenc2_read_slice_len(struct rk_mpp_hw *hw,
					  struct rk_mpp_job *job,
					  u32 *irq_status);
static int rk_mpp_execute_jobs(struct rk_mpp_batch_state *batch);
static int rk_mpp_job_store_reg_write(struct rk_mpp_job *job,
				      const struct rk_mpp_job_req *job_req);
static int rk_mpp_job_hold_import(struct rk_mpp_job *job,
				  struct rk_mpp_import *import);
static struct rk_mpp_reg_binding *
rk_mpp_job_find_reg_binding(struct rk_mpp_job *job, u32 index);
static struct rk_mpp_reg_binding *
rk_mpp_job_append_reg_binding(struct rk_mpp_job *job);
static int rk_mpp_job_hold_explicit_iova(struct rk_mpp_job *job, u32 index);
static int rk_mpp_job_store_reg_offsets(struct rk_mpp_job *job,
					const struct rk_mpp_job_req *job_req);
static int rk_mpp_job_apply_reg_offsets(struct rk_mpp_job *job);
static int rk_mpp_job_translate_reg_image(struct rk_mpp_job *job);
static int rk_mpp_job_ensure_reg_bytes(struct rk_mpp_job *job, u32 reg_bytes);
static int rk_mpp_job_validate_explicit_iovas(struct rk_mpp_job *job);
static int rk_mpp_rkvdec2_validate(
	struct rk_mpp_job *job, const struct rk_mpp_reg_image *image);
static int rk_mpp_job_write_regs(struct rk_mpp_job *job,
				 const struct rk_mpp_reg_image *image,
				 u32 start_offset, u32 *start_value,
				 bool *start_seen);
static int
rk_mpp_av1_build_afbc_config(struct rk_mpp_job *job,
			     const struct rk_mpp_reg_image *image,
			     struct rk_mpp_av1_afbc_config *config);
static int
rk_mpp_av1_afbc_required_span(u32 width, u32 height, u32 bits_per_pixel,
			      u64 header_size, u64 *required_span);
static bool
rk_mpp_av1_afbc_ack_locked(struct rk_mpp_hw *hw,
			   bool *generation_observed);
static int rk_mpp_av1_publish_and_start(struct rk_mpp_hw *hw,
					u64 generation, bool afbc_enabled,
					u32 start_value);
static int rk_mpp_job_select_hw(struct rk_mpp_job *job);
static void rk_mpp_kunit_device_release(struct device *dev);

static struct sg_table *
rk_mpp_kunit_dmabuf_map(struct dma_buf_attachment *attach,
			enum dma_data_direction direction)
{
	return ERR_PTR(-EOPNOTSUPP);
}

static void rk_mpp_kunit_dmabuf_unmap(struct dma_buf_attachment *attach,
				      struct sg_table *sgt,
				      enum dma_data_direction direction)
{
}

static void rk_mpp_kunit_dmabuf_release(struct dma_buf *dmabuf)
{
	kfree(dmabuf->priv);
}

static const struct dma_buf_ops rk_mpp_kunit_dmabuf_ops = {
	.map_dma_buf = rk_mpp_kunit_dmabuf_map,
	.unmap_dma_buf = rk_mpp_kunit_dmabuf_unmap,
	.release = rk_mpp_kunit_dmabuf_release,
};

static void rk_mpp_kunit_close_fd(void *data)
{
	close_fd((unsigned long)data);
}

static void rk_mpp_kunit_put_device(void *data)
{
	put_device(data);
}

static void rk_mpp_kunit_pm_runtime_disable(void *data)
{
	pm_runtime_disable(data);
}

static void rk_mpp_kunit_dma_buf_put(void *data)
{
	dma_buf_put(data);
}

static void rk_mpp_kunit_batch_release(void *data)
{
	rk_mpp_batch_release_jobs(data);
}

static void rk_mpp_kunit_cancel_hw_work(void *data)
{
	struct rk_mpp_hw *hw = data;

	cancel_work_sync(&hw->iommu_fault_work);
	cancel_delayed_work_sync(&hw->timeout_work);
}

/*
 * Build a fixture hardware object the way probe does.  Cases set only what
 * their scenario needs on top: back-pointers, register windows, match data,
 * and a reference count other than probe's one.  The work items are cancelled
 * before KUnit frees the object.
 */
static int rk_mpp_kunit_hw_init(struct kunit *test, struct rk_mpp_hw *hw,
				bool coordinator)
{
	rk_mpp_hw_state_init(hw, coordinator);

	return kunit_add_action_or_reset(test, rk_mpp_kunit_cancel_hw_work,
					 hw);
}

static struct rk_mpp_hw *
rk_mpp_kunit_alloc_hw(struct kunit *test, bool coordinator)
{
	struct rk_mpp_hw *hw;

	hw = kunit_kzalloc(test, sizeof(*hw), GFP_KERNEL);
	if (!hw || rk_mpp_kunit_hw_init(test, hw, coordinator))
		return NULL;

	return hw;
}

static bool rk_mpp_kunit_put_active_ref(struct rk_mpp_hw *hw)
{
	struct rk_mpp_activation_ref ref = {};
	unsigned long flags;
	bool moved;

	spin_lock_irqsave(&hw->lock, flags);
	moved = rk_mpp_activation_ref_move(&ref, &hw->active_ref);
	spin_unlock_irqrestore(&hw->lock, flags);

	return moved && rk_mpp_activation_ref_put(&ref);
}

struct rk_mpp_kunit_service {
	struct rk_mpp_service service;
	struct rk_mpp_debug_event events[RK_MPP_DEBUG_EVENT_COUNT];
};

static void rk_mpp_kunit_cancel_service_work(void *data)
{
	struct rk_mpp_service *srv = data;

	cancel_work_sync(&srv->sched_work);
}

static struct rk_mpp_service *
rk_mpp_kunit_alloc_service(struct kunit *test)
{
	struct rk_mpp_kunit_service *ctx;
	int ret;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return NULL;
	rk_mpp_service_state_init(&ctx->service);
	ctx->service.debug_events = ctx->events;
	ret = kunit_add_action_or_reset(test,
					rk_mpp_kunit_cancel_service_work,
					&ctx->service);
	if (ret)
		return NULL;

	return &ctx->service;
}

struct rk_mpp_kunit_vp9_cleanup {
	struct rk_mpp_job *job;
	struct rk_mpp_import *import;
};

static void rk_mpp_kunit_vp9_cleanup(void *data)
{
	struct rk_mpp_kunit_vp9_cleanup *cleanup = data;
	struct rk_mpp_job *job = cleanup->job;

	while (job->import_count)
		rk_mpp_import_put(job->imports[--job->import_count]);
	kfree(job->imports);
	job->imports = NULL;
	job->import_capacity = 0;
	if (!list_empty(&cleanup->import->link))
		list_del_init(&cleanup->import->link);
	rk_mpp_import_put(cleanup->import);
}

KUNIT_DEFINE_ACTION_WRAPPER(rk_mpp_kunit_kfree, kfree, const void *);

static int rk_mpp_kunit_dmabuf_fd(struct kunit *test, size_t size,
				  struct dma_buf **held_dmabuf)
{
	DEFINE_DMA_BUF_EXPORT_INFO(exp_info);
	struct dma_buf *dmabuf;
	void *priv;
	int reserved_fd;
	int fd;
	int ret;

	reserved_fd = get_unused_fd_flags(O_CLOEXEC);
	if (reserved_fd < 0)
		return reserved_fd;

	priv = kzalloc(1, GFP_KERNEL);
	if (!priv) {
		ret = -ENOMEM;
		goto put_reserved_fd;
	}

	exp_info.ops = &rk_mpp_kunit_dmabuf_ops;
	exp_info.size = size;
	exp_info.flags = O_RDWR;
	exp_info.priv = priv;
	dmabuf = dma_buf_export(&exp_info);
	if (IS_ERR(dmabuf)) {
		ret = PTR_ERR(dmabuf);
		kfree(priv);
		goto put_reserved_fd;
	}

	fd = dma_buf_fd(dmabuf, O_CLOEXEC);
	put_unused_fd(reserved_fd);
	if (fd < 0) {
		dma_buf_put(dmabuf);
		return fd;
	}
	if (fd > 0x3ff) {
		close_fd(fd);
		return -EMFILE;
	}

	dmabuf = dma_buf_get(fd);
	if (IS_ERR(dmabuf)) {
		close_fd(fd);
		return PTR_ERR(dmabuf);
	}
	ret = kunit_add_action_or_reset(test, rk_mpp_kunit_close_fd,
					(void *)(unsigned long)fd);
	if (ret) {
		dma_buf_put(dmabuf);
		return ret;
	}
	ret = kunit_add_action_or_reset(test, rk_mpp_kunit_dma_buf_put,
					dmabuf);
	if (ret)
		return ret;

	*held_dmabuf = dmabuf;

	return fd;

put_reserved_fd:
	put_unused_fd(reserved_fd);
	return ret;
}

static void __user *rk_mpp_kunit_user_payload(struct kunit *test,
					      const void *src, size_t size)
{
	unsigned long useraddr;
	void __user *dst;

	useraddr = kunit_vm_mmap(test, NULL, 0, PAGE_ALIGN(size ? size : 1),
				 PROT_READ | PROT_WRITE,
				 MAP_ANONYMOUS | MAP_PRIVATE, 0);
	if (!useraddr || useraddr >= TASK_SIZE) {
		KUNIT_FAIL(test, "failed to allocate userspace payload");
		return NULL;
	}

	dst = (void __user *)useraddr;
	if (size && copy_to_user(dst, src, size)) {
		KUNIT_FAIL(test, "failed to copy userspace payload");
		return NULL;
	}

	return dst;
}

static void rk_mpp_check_cmd_v1_kunit(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, rk_mpp_check_cmd_v1(MPP_CMD_QUERY_HW_SUPPORT), 0);
	KUNIT_EXPECT_EQ(test, rk_mpp_check_cmd_v1(MPP_CMD_INIT_CLIENT_TYPE), 0);
	KUNIT_EXPECT_EQ(test, rk_mpp_check_cmd_v1(MPP_CMD_SET_REG_WRITE), 0);
	KUNIT_EXPECT_EQ(test, rk_mpp_check_cmd_v1(MPP_CMD_POLL_HW_FINISH), 0);
	KUNIT_EXPECT_EQ(test, rk_mpp_check_cmd_v1(MPP_CMD_POLL_HW_IRQ), 0);
	KUNIT_EXPECT_EQ(test, rk_mpp_check_cmd_v1(MPP_CMD_RESET_SESSION), 0);
	KUNIT_EXPECT_EQ(test, rk_mpp_check_cmd_v1(MPP_CMD_SET_ERR_REF_HACK), 0);

	KUNIT_EXPECT_EQ(test, rk_mpp_check_cmd_v1(MPP_CMD_QUERY_BUTT), -EINVAL);
	KUNIT_EXPECT_EQ(test, rk_mpp_check_cmd_v1(MPP_CMD_INIT_BUTT), -EINVAL);
	KUNIT_EXPECT_EQ(test, rk_mpp_check_cmd_v1(MPP_CMD_SEND_BUTT), -EINVAL);
	KUNIT_EXPECT_EQ(test, rk_mpp_check_cmd_v1(MPP_CMD_POLL_BUTT), -EINVAL);
	KUNIT_EXPECT_EQ(test, rk_mpp_check_cmd_v1(MPP_CMD_CONTROL_BUTT), -EINVAL);
	KUNIT_EXPECT_EQ(test, rk_mpp_check_cmd_v1(U32_MAX), -EINVAL);
}

static void rk_mpp_check_msg_flags_kunit(struct kunit *test)
{
	u32 job_flags = MPP_FLAGS_MULTI_MSG | MPP_FLAGS_REG_FD_NO_TRANS |
			MPP_FLAGS_SCL_FD_NO_TRANS |
			MPP_FLAGS_REG_OFFSET_ALONE;
	u32 poll_flags = job_flags | MPP_FLAGS_LAST_MSG |
			 MPP_FLAGS_POLL_NON_BLOCK;

	KUNIT_EXPECT_EQ(test,
			rk_mpp_check_msg_flags(MPP_CMD_QUERY_HW_SUPPORT,
					       MPP_FLAGS_LAST_MSG), 0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_check_msg_flags(MPP_CMD_SET_REG_WRITE,
					       job_flags), 0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_check_msg_flags(MPP_CMD_POLL_HW_FINISH,
					       poll_flags), 0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_check_msg_flags(MPP_CMD_QUERY_HW_SUPPORT,
					       MPP_FLAGS_REG_FD_NO_TRANS),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_check_msg_flags(MPP_CMD_SET_REG_WRITE,
					       MPP_FLAGS_POLL_NON_BLOCK),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_check_msg_flags(MPP_CMD_SET_REG_WRITE,
					       MPP_FLAGS_SECURE_MODE),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_check_msg_flags(MPP_CMD_SET_REG_WRITE, BIT(31)),
			-EINVAL);
}

static void rk_mpp_get_cmd_butt_kunit(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, (__u32)MPP_CMD_QUERY_BASE,
			(__u32)MPP_CMD_QUERY_HW_SUPPORT);
	KUNIT_EXPECT_EQ(test, rk_mpp_get_cmd_butt(MPP_CMD_QUERY_BASE),
			(__u32)MPP_CMD_QUERY_BUTT);
	KUNIT_EXPECT_EQ(test, rk_mpp_get_cmd_butt(MPP_CMD_INIT_BASE),
			(__u32)MPP_CMD_INIT_BUTT);
	KUNIT_EXPECT_EQ(test, rk_mpp_get_cmd_butt(MPP_CMD_SEND_BASE),
			(__u32)MPP_CMD_SEND_BUTT);
	KUNIT_EXPECT_EQ(test, rk_mpp_get_cmd_butt(MPP_CMD_POLL_BASE),
			(__u32)MPP_CMD_POLL_BUTT);
	KUNIT_EXPECT_EQ(test, rk_mpp_get_cmd_butt(MPP_CMD_CONTROL_BASE),
			(__u32)MPP_CMD_CONTROL_BUTT);
}

static void rk_mpp_msg_v1_to_request_kunit(struct kunit *test)
{
	struct rk_mpp_msg_v1 msg = {
		.cmd = MPP_CMD_SET_REG_WRITE,
		.flags = MPP_FLAGS_MULTI_MSG | MPP_FLAGS_LAST_MSG,
		.size = 128,
		.offset = 64,
		.data_ptr = 0x12345000,
	};
	struct mpp_request req = {};

	rk_mpp_msg_v1_to_request(&msg, &req);

	KUNIT_EXPECT_EQ(test, req.cmd, msg.cmd);
	KUNIT_EXPECT_EQ(test, req.flags, msg.flags);
	KUNIT_EXPECT_EQ(test, req.size, msg.size);
	KUNIT_EXPECT_EQ(test, req.offset, msg.offset);
	KUNIT_EXPECT_EQ(test, (uintptr_t)req.data, (uintptr_t)msg.data_ptr);
}

static void rk_mpp_cmd_copies_payload_kunit(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_cmd_copies_payload(MPP_CMD_SET_REG_WRITE));
	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_cmd_copies_payload(MPP_CMD_SET_REG_ADDR_OFFSET));
	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_cmd_copies_payload(MPP_CMD_SET_RCB_INFO));

	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_cmd_copies_payload(MPP_CMD_SET_REG_READ));
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_cmd_copies_payload(MPP_CMD_POLL_HW_FINISH));
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_cmd_copies_payload(MPP_CMD_TRANS_FD_TO_IOVA));
}

static void rk_mpp_fd_array_count_kunit(struct kunit *test)
{
	struct mpp_request req = {};
	u32 count = U32_MAX;

	KUNIT_EXPECT_EQ(test, rk_mpp_fd_array_count(&req, &count), -EINVAL);

	req.size = sizeof(u32) - 1;
	KUNIT_EXPECT_EQ(test, rk_mpp_fd_array_count(&req, &count), -EINVAL);
	req.size = sizeof(u32) + 1;
	KUNIT_EXPECT_EQ(test, rk_mpp_fd_array_count(&req, &count), -EINVAL);
	req.size = RK_MPP_MAX_REG_TRANS_NUM * sizeof(u32) + sizeof(u32);
	KUNIT_EXPECT_EQ(test, rk_mpp_fd_array_count(&req, &count), -EINVAL);

	req.size = sizeof(u32);
	KUNIT_EXPECT_EQ(test, rk_mpp_fd_array_count(&req, &count), 0);
	KUNIT_EXPECT_EQ(test, count, 1U);
	req.size = RK_MPP_MAX_REG_TRANS_NUM * sizeof(u32);
	KUNIT_EXPECT_EQ(test, rk_mpp_fd_array_count(&req, &count), 0);
	KUNIT_EXPECT_EQ(test, count, (u32)RK_MPP_MAX_REG_TRANS_NUM);
}

static void rk_mpp_set_err_ref_hack_kunit(struct kunit *test)
{
	u8 heap_payload[129] = {};
	u32 stack_payload = 1;
	struct rk_mpp_session session = {};
	struct mpp_request req = {
		.cmd = MPP_CMD_SET_ERR_REF_HACK,
		.size = sizeof(stack_payload),
	};

	mutex_init(&session.lock);
	req.data = rk_mpp_kunit_user_payload(test, &stack_payload,
					     sizeof(stack_payload));
	KUNIT_ASSERT_NOT_NULL(test, req.data);

	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(&session, &req, NULL),
			-EINVAL);

	session.initialized = true;
	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(&session, &req, NULL), 0);

	req.size = 0;
	req.data = NULL;
	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(&session, &req, NULL), 0);

	req.size = sizeof(heap_payload);
	req.data = rk_mpp_kunit_user_payload(test, heap_payload,
					     sizeof(heap_payload));
	KUNIT_ASSERT_NOT_NULL(test, req.data);
	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(&session, &req, NULL), 0);

	req.size = PAGE_SIZE + 1;
	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(&session, &req, NULL),
			-ENOMEM);

	req.size = sizeof(stack_payload);
	req.data = (void __user *)ULONG_MAX;
	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(&session, &req, NULL),
			-EINVAL);
}

static void rk_mpp_store_codec_info_kunit(struct kunit *test)
{
	struct rk_mpp_codec_info_elem elems[] = {
		{
			.type = RK_MPP_DEC_INFO_WIDTH,
			.flag = 1,
			.data = 1920,
		}, {
			.type = 0,
			.flag = 1,
			.data = 111,
		}, {
			.type = RK_MPP_DEC_INFO_HEIGHT,
			.flag = 2,
			.data = 1080,
		}, {
			.type = RK_MPP_DEC_INFO_BITDEPTH,
			.flag = RK_MPP_CODEC_INFO_FLAG_BUTT,
			.data = 12,
		}, {
			.type = RK_MPP_DEC_INFO_BUTT,
			.flag = 1,
			.data = 4096,
		}, {
			.type = RK_MPP_DEC_INFO_BITDEPTH,
			.flag = 1,
			.data = 10,
		},
	};
	u8 payload[sizeof(elems) + 3] = {};
	struct rk_mpp_session session = {
		.client_type = RK_MPP_DEVICE_RKVDEC,
	};
	struct mpp_request req = {
		.size = sizeof(payload),
	};

	mutex_init(&session.lock);
	memcpy(payload, elems, sizeof(elems));
	req.data = rk_mpp_kunit_user_payload(test, payload, sizeof(payload));
	KUNIT_ASSERT_NOT_NULL(test, req.data);

	KUNIT_EXPECT_EQ(test, rk_mpp_store_codec_info(&session, &req), 0);
	KUNIT_EXPECT_EQ(test,
			session.codec_info[RK_MPP_DEC_INFO_WIDTH].flag, 1U);
	KUNIT_EXPECT_EQ(test,
			session.codec_info[RK_MPP_DEC_INFO_WIDTH].val, 1920ULL);
	KUNIT_EXPECT_EQ(test,
			session.codec_info[RK_MPP_DEC_INFO_HEIGHT].flag, 2U);
	KUNIT_EXPECT_EQ(test,
			session.codec_info[RK_MPP_DEC_INFO_HEIGHT].val, 1080ULL);
	KUNIT_EXPECT_EQ(test,
			session.codec_info[RK_MPP_DEC_INFO_BITDEPTH].flag, 1U);
	KUNIT_EXPECT_EQ(test,
			session.codec_info[RK_MPP_DEC_INFO_BITDEPTH].val, 10ULL);
	KUNIT_EXPECT_EQ(test, session.codec_info[0].flag, 0U);
	KUNIT_EXPECT_EQ(test, session.codec_info[0].val, 0ULL);
	KUNIT_EXPECT_EQ(test,
			session.codec_info[RK_MPP_DEC_INFO_BUTT].flag, 0U);
	KUNIT_EXPECT_EQ(test,
			session.codec_info[RK_MPP_DEC_INFO_BUTT].val, 0ULL);
}

static void rk_mpp_dma_contiguous_span_kunit(struct kunit *test)
{
	struct scatterlist sgl[2];
	struct sg_table sgt = {
		.sgl = sgl,
		.nents = ARRAY_SIZE(sgl),
		.orig_nents = ARRAY_SIZE(sgl),
	};
	struct rk_mpp_import import = {};
	struct dma_buf *dmabuf;
	dma_addr_t base = DMA_MAPPING_ERROR;
	dma_addr_t iova = DMA_MAPPING_ERROR;

	KUNIT_EXPECT_EQ(test, rk_mpp_dma_u32_span(0, 1), 0);
	KUNIT_EXPECT_EQ(test, rk_mpp_dma_u32_span(U32_MAX, 1), 0);
	KUNIT_EXPECT_EQ(test, rk_mpp_dma_u32_span(0, 0), -EINVAL);
	KUNIT_EXPECT_EQ(test, rk_mpp_dma_u32_span(U32_MAX, 2), -EOVERFLOW);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_dma_u32_span((dma_addr_t)U32_MAX + 1, 1),
			-EOVERFLOW);

	sg_init_table(sgl, ARRAY_SIZE(sgl));
	sg_dma_address(&sgl[0]) = 0x1000;
	sg_dma_len(&sgl[0]) = 0x1000;
	sg_dma_address(&sgl[1]) = 0x2000;
	sg_dma_len(&sgl[1]) = 0x2000;

	KUNIT_EXPECT_EQ(test,
			rk_mpp_dma_contiguous_span(&sgt, 0x2800, &base), 0);
	KUNIT_EXPECT_EQ(test, base, (dma_addr_t)0x1000);

	sg_dma_address(&sgl[1]) = 0x3000;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_dma_contiguous_span(&sgt, 0x2000, &base),
			-ERANGE);

	sg_dma_address(&sgl[1]) = 0x2000;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_dma_contiguous_span(&sgt, 0x3001, &base),
			-ERANGE);

	sgt.nents = 1;
	sg_dma_address(&sgl[0]) = 0xfffff000;
	sg_dma_len(&sgl[0]) = 0x1000;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_dma_contiguous_span(&sgt, 0x1000, &base), 0);
	KUNIT_EXPECT_EQ(test, base, (dma_addr_t)0xfffff000);

	sg_dma_len(&sgl[0]) = 0x1001;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_dma_contiguous_span(&sgt, 0x1000, &base),
			-EOVERFLOW);

	sg_dma_address(&sgl[0]) = DMA_BIT_MASK(32) + 1;
	sg_dma_len(&sgl[0]) = 1;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_dma_contiguous_span(&sgt, 1, &base),
			-EOVERFLOW);

	sg_dma_address(&sgl[0]) = 0x1000;
	sg_dma_len(&sgl[0]) = 0;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_dma_contiguous_span(&sgt, 1, &base), -EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_dma_contiguous_span(&sgt, 0, &base), -EINVAL);

	dmabuf = kunit_kzalloc(test, sizeof(*dmabuf), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dmabuf);
	dmabuf->size = 0x2000;
	import.dmabuf = dmabuf;
	import.iova = 0x1000;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_import_iova_at_offset(&import, 0x1fff, &iova), 0);
	KUNIT_EXPECT_EQ(test, iova, (dma_addr_t)0x2fff);
	/* The generic helper describes dereferenceable addresses, not limits. */
	KUNIT_EXPECT_EQ(test,
			rk_mpp_import_iova_at_offset(&import, 0x2000, &iova),
			-ERANGE);
	{
		struct rk_mpp_job job = {
			.client_type = RK_MPP_DEVICE_RKVENC,
		};

		KUNIT_EXPECT_EQ(test,
				rk_mpp_job_iova_at_offset(
					&job, RK_MPP_RKVENC_BS_TOP_WORD,
					&import, 0x2000, &iova),
				0);
		KUNIT_EXPECT_EQ(test, iova, (dma_addr_t)0x3000);
		KUNIT_EXPECT_EQ(test,
				rk_mpp_job_iova_at_offset(
					&job, RK_MPP_RKVENC_BS_TOP_WORD + 1,
					&import, 0x2000, &iova),
				-ERANGE);
		job.client_type = RK_MPP_DEVICE_RKVDEC;
		KUNIT_EXPECT_EQ(test,
				rk_mpp_job_iova_at_offset(
					&job, RK_MPP_RKVENC_BS_TOP_WORD,
					&import, 0x2000, &iova),
				-ERANGE);
	}
	KUNIT_EXPECT_EQ(test,
			rk_mpp_import_iova_at_offset(&import, 0x2001, &iova),
			-ERANGE);

	dmabuf->size = 2;
	import.iova = U32_MAX;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_import_iova_at_offset(&import, 1, &iova),
			-EOVERFLOW);
	KUNIT_EXPECT_EQ(test, rk_mpp_import_iova_at_offset(NULL, 0, &iova),
			-EINVAL);
}

static void rk_mpp_clock_count_kunit(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_clock_count(true, -EPROBE_DEFER),
			-EPROBE_DEFER);
	KUNIT_EXPECT_EQ(test, rk_mpp_validate_clock_count(true, 0),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, rk_mpp_validate_clock_count(true, 3), 3);
	KUNIT_EXPECT_EQ(test, rk_mpp_validate_clock_count(false, 0), 0);
}

static void rk_mpp_mmio_size_kunit(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, rk_mpp_validate_mmio_size(0, 0, 0), 0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_mmio_size(RK_MPP_RKVENC2_MIN_REG_SIZE,
						  0, 0),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_mmio_size(RK_MPP_RKVENC2_MIN_REG_SIZE,
						  1,
						  RK_MPP_RKVENC2_MIN_REG_SIZE - 1),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_mmio_size(RK_MPP_RKVENC2_MIN_REG_SIZE,
						  1,
						  RK_MPP_RKVENC2_MIN_REG_SIZE),
			0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_mmio_size(RK_MPP_RKVDEC2_MIN_REG_SIZE,
						  1,
						  RK_MPP_RKVDEC2_MIN_REG_SIZE - 1),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_mmio_size(RK_MPP_RKVDEC2_MIN_REG_SIZE,
						  1,
						  RK_MPP_RKVDEC2_MIN_REG_SIZE),
			0);
}

static void rk_mpp_av1_reg_layout_kunit(struct kunit *test)
{
	resource_size_t sizes[RK_MPP_MAX_HW_REGS] = {
		RK_MPP_AV1_VCD_MIN_REG_SIZE,
		RK_MPP_AV1_CACHE_MIN_REG_SIZE,
		RK_MPP_AV1_AFBC_MIN_REG_SIZE,
	};
	u32 region = U32_MAX;
	u32 offset = U32_MAX;

	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_mmio_layout(&rk_mpp_av1_reg_layout, 3,
						    sizes),
			0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_mmio_layout(&rk_mpp_av1_reg_layout, 2,
						    sizes),
			-EINVAL);

	sizes[1]--;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_mmio_layout(&rk_mpp_av1_reg_layout, 3,
						    sizes),
			-EINVAL);
	sizes[1]++;

	KUNIT_ASSERT_EQ(test,
			rk_mpp_reg_region_for_span(&rk_mpp_av1_reg_layout, 0,
						   sizeof(u32), &region,
						   &offset),
			0);
	KUNIT_EXPECT_EQ(test, region, 0U);
	KUNIT_EXPECT_EQ(test, offset, 0U);

	KUNIT_ASSERT_EQ(test,
			rk_mpp_reg_region_for_span(&rk_mpp_av1_reg_layout,
						   RK_MPP_AV1_CACHE_ABI_OFFSET +
						   0x34, sizeof(u32),
						   &region, &offset),
			0);
	KUNIT_EXPECT_EQ(test, region, 1U);
	KUNIT_EXPECT_EQ(test, offset, 0x34U);

	KUNIT_ASSERT_EQ(test,
			rk_mpp_reg_region_for_span(&rk_mpp_av1_reg_layout,
						   RK_MPP_AV1_AFBC_ABI_OFFSET +
						   0x34c, sizeof(u32),
						   &region, &offset),
			0);
	KUNIT_EXPECT_EQ(test, region, 2U);
	KUNIT_EXPECT_EQ(test, offset, 0x34cU);

	KUNIT_EXPECT_EQ(test,
			rk_mpp_reg_region_for_span(&rk_mpp_av1_reg_layout,
						   1, sizeof(u32),
						   &region, &offset),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_reg_region_for_span(&rk_mpp_av1_reg_layout,
						   0x7fc, 2 * sizeof(u32),
						   &region, &offset),
			-ERANGE);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_reg_region_for_span(&rk_mpp_av1_reg_layout,
						   RK_MPP_AV1_AFBC_ABI_OFFSET +
						   RK_MPP_AV1_AFBC_MIN_REG_SIZE,
						   sizeof(u32),
						   &region, &offset),
			-ERANGE);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_reg_region_for_span(&rk_mpp_av1_reg_layout,
						   U32_MAX - 3,
						   2 * sizeof(u32),
						   &region, &offset),
			-EOVERFLOW);
}

static void rk_mpp_av1_lazy_regions_kunit(struct kunit *test)
{
	u32 vcd[] = { 0x11223344, 0x55667788 };
	u32 cache = 0xa5a5a5a5;
	u32 afbc = 0x5a5a5a5a;
	struct rk_mpp_job *job;
	struct rk_mpp_job_req reqs[] = {
		{
			.req = {
				.cmd = MPP_CMD_SET_REG_WRITE,
				.offset = 0,
				.size = sizeof(vcd),
			},
			.payload = vcd,
		},
		{
			.req = {
				.cmd = MPP_CMD_SET_REG_WRITE,
				.offset = RK_MPP_AV1_CACHE_ABI_OFFSET + 0x34,
				.size = sizeof(cache),
			},
			.payload = &cache,
		},
		{
			.req = {
				.cmd = MPP_CMD_SET_REG_WRITE,
				.offset = RK_MPP_AV1_AFBC_ABI_OFFSET + 0x100,
				.size = sizeof(afbc),
			},
			.payload = &afbc,
		},
	};
	u32 i;

	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	job->client_type = RK_MPP_DEVICE_AV1DEC;

	for (i = 0; i < ARRAY_SIZE(reqs); i++)
		KUNIT_ASSERT_EQ(test,
				rk_mpp_job_store_reg_write(job, &reqs[i]), 0);

	KUNIT_ASSERT_NOT_NULL(test, job->reg_builder.image.regions[0].regs);
	KUNIT_ASSERT_NOT_NULL(test, job->reg_builder.image.regions[1].regs);
	KUNIT_ASSERT_NOT_NULL(test, job->reg_builder.image.regions[2].regs);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.regions[0].reg_bytes,
			(u32)sizeof(vcd));
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.regions[1].reg_bytes, 0x38U);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.regions[2].reg_bytes, 0x104U);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.regions[0].regs[0], vcd[0]);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.regions[0].regs[1], vcd[1]);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.regions[1].regs[0x34 / 4], cache);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.regions[2].regs[0x100 / 4], afbc);

	for (i = 0; i < RK_MPP_MAX_REGIONS; i++)
		kfree(job->reg_builder.image.regions[i].regs);
}

static void rk_mpp_av1_dynamic_metadata_kunit(struct kunit *test)
{
	const u32 av1_binding_count = ARRAY_SIZE(rk_mpp_av1_vcd_regs) +
				      ARRAY_SIZE(rk_mpp_av1_cache_regs) +
				      ARRAY_SIZE(rk_mpp_av1_afbc_regs);
	struct rk_mpp_import *imports;
	struct rk_mpp_job *job;
	u32 binding_index = 0;
	u32 region_index;

	KUNIT_ASSERT_GT(test, av1_binding_count,
			(u32)RK_MPP_MAX_REG_TRANS_NUM);
	KUNIT_EXPECT_EQ(test, av1_binding_count, 103U);

	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	imports = kunit_kcalloc(test, av1_binding_count, sizeof(*imports),
				GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, imports);

	for (region_index = 0;
	     region_index < ARRAY_SIZE(rk_mpp_av1_tables);
	     region_index++) {
		const struct rk_mpp_trans_table *table =
			&rk_mpp_av1_tables[region_index];
		const struct rk_mpp_reg_region_desc *region =
			&rk_mpp_av1_reg_layout.regions[region_index];
		u32 i;

		for (i = 0; i < table->count; i++) {
			struct rk_mpp_reg_binding *binding;
			u32 mapped_region;
			u32 region_offset;
			u32 index = region->abi_offset / sizeof(u32) +
				    table->regs[i];
			int ret;

			ret = rk_mpp_reg_region_for_span(&rk_mpp_av1_reg_layout,
							 index * sizeof(u32),
							 sizeof(u32),
							 &mapped_region,
							 &region_offset);
			KUNIT_ASSERT_EQ(test, ret, 0);
			KUNIT_EXPECT_EQ(test, mapped_region, region_index);
			KUNIT_EXPECT_EQ(test, region_offset,
					(u32)table->regs[i] * sizeof(u32));
			ret = rk_mpp_job_hold_import(job,
						     &imports[binding_index]);
			KUNIT_ASSERT_EQ(test, ret, 0);
			binding = rk_mpp_job_append_reg_binding(job);
			KUNIT_ASSERT_FALSE(test, IS_ERR(binding));
			binding->index = index;
			binding->import = &imports[binding_index];
			KUNIT_EXPECT_PTR_EQ(test,
					    rk_mpp_job_find_reg_binding(job,
									index),
					    binding);
			binding_index++;
		}
	}

	KUNIT_EXPECT_EQ(test, binding_index, av1_binding_count);
	KUNIT_EXPECT_EQ(test, job->import_count, av1_binding_count);
	KUNIT_EXPECT_GE(test, job->import_capacity, av1_binding_count);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.binding_count,
			av1_binding_count);
	KUNIT_EXPECT_GE(test, job->reg_builder.image.binding_capacity,
			av1_binding_count);

	kfree(job->imports);
	kfree(job->reg_builder.image.bindings);
}

static void rk_mpp_av1_post_offset_provenance_kunit(struct kunit *test)
{
	struct rk_mpp_reg_binding binding = {
		.index = 65,
	};
	struct dma_buf dmabuf = {
		.size = 0x100,
	};
	struct rk_mpp_import import = {
		.dmabuf = &dmabuf,
		.iova = 0x80000000,
	};
	struct rk_mpp_session *session;
	struct rk_mpp_job *job;
	struct rk_mpp_hw *hw;
	struct device *dev;
	u32 *regs;

	session = kunit_kzalloc(test, sizeof(*session), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev);
	regs = kunit_kcalloc(test, 512, sizeof(*regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	rk_mpp_activation_init(job);

	mutex_init(&session->lock);
	mutex_init(&session->explicit_map_lock);
	INIT_LIST_HEAD(&session->imports);
	hw->dev = dev;
	job->session = session;
	job->current_activation->selected_hw = hw;
	job->client_type = RK_MPP_DEVICE_AV1DEC;
	job->reg_builder.image.regs = regs;
	job->reg_builder.image.reg_words = 512;
	job->reg_builder.image.reg_bytes = 512 * sizeof(*regs);
	job->reg_builder.image.offsets[0].index = 65;
	job->reg_builder.image.offsets[0].offset = 0x1000;
	job->reg_builder.image.offset_count = 1;

	/* An optional zero fd cannot become an unretained DMA literal. */
	KUNIT_EXPECT_EQ(test, rk_mpp_job_translate_reg_image(job), 0);
	KUNIT_EXPECT_EQ(test, regs[65], 0U);

	job->reg_builder.image.translated = false;
	binding.import = &import;
	job->reg_builder.image.bindings = &binding;
	job->reg_builder.image.binding_count = 1;
	job->reg_builder.image.offsets[0].offset = 0x40;
	regs[65] = lower_32_bits(import.iova);
	KUNIT_ASSERT_EQ(test, rk_mpp_job_translate_reg_image(job), 0);
	KUNIT_EXPECT_EQ(test, binding.offset, 0x40U);
	KUNIT_EXPECT_EQ(test, regs[65], 0x80000040U);

	/* AV1 address registers are dereferenceable and reject exact-end. */
	job->reg_builder.image.translated = false;
	binding.offset = 0;
	regs[65] = lower_32_bits(import.iova);
	job->reg_builder.image.offsets[0].offset = (u32)dmabuf.size;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_translate_reg_image(job), -ERANGE);
	KUNIT_EXPECT_EQ(test, binding.offset, 0U);

	/* One byte further is a genuine out-of-bounds address. */
	job->reg_builder.image.translated = false;
	binding.offset = 0;
	regs[65] = lower_32_bits(import.iova);
	job->reg_builder.image.offsets[0].offset = (u32)dmabuf.size + 1;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_translate_reg_image(job), -ERANGE);
}

static void rk_mpp_av1_afbc_config_kunit(struct kunit *test)
{
	struct rk_mpp_reg_binding binding = {
		.index = RK_MPP_AV1_AFBC_OUTPUT_WORD,
	};
	struct dma_buf dmabuf = {
		.size = SZ_8M,
	};
	struct rk_mpp_import import = {
		.dmabuf = &dmabuf,
		.iova = 0x80000000,
	};
	struct rk_mpp_av1_afbc_config config;
	struct rk_mpp_job *job;
	u64 required_span;
	u32 *regs;
	int ret;

	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	regs = kunit_kcalloc(test, 512, sizeof(*regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	job->client_type = RK_MPP_DEVICE_AV1DEC;
	job->reg_builder.image.regs = regs;
	job->reg_builder.image.reg_words = 512;
	job->reg_builder.image.reg_bytes = 512 * sizeof(*regs);
	job->reg_builder.image.bindings = &binding;
	job->reg_builder.image.binding_count = 1;
	binding.import = &import;

	regs[RK_MPP_AV1_PP_CONFIG_WORD] = RK_MPP_AV1_PP_TILE_16X16;
	regs[RK_MPP_AV1_DIMENSIONS_WORD] = (240U << 19) | (135U << 6);
	regs[RK_MPP_AV1_BIT_DEPTH_WORD] = 0;
	regs[RK_MPP_AV1_PADDING_WORD] =
		(1U << 16) | (2U << 20) | (3U << 24) | (4U << 28);
	regs[RK_MPP_AV1_AFBC_OUTPUT_WORD] = lower_32_bits(import.iova);

	KUNIT_ASSERT_EQ(test,
			rk_mpp_av1_build_afbc_config(
				job, &job->reg_builder.image, &config), 0);
	KUNIT_EXPECT_TRUE(test, config.enabled);
	KUNIT_EXPECT_EQ(test, config.format, 9U);
	KUNIT_EXPECT_EQ(test, config.header_base, 0x80000000U);
	KUNIT_EXPECT_EQ(test, config.payload_base, 0x80020900U);
	KUNIT_EXPECT_EQ(test, config.input_base, 0x80000000U);
	KUNIT_EXPECT_EQ(test, config.input_stride, 1926U);
	KUNIT_EXPECT_EQ(test, config.input_size, (1084U << 15) | 1926U);

	ret = rk_mpp_av1_afbc_required_span(1926, 1084,
					    RK_MPP_AV1_AFBC_8BIT_BPP,
					    0x20900, &required_span);
	KUNIT_ASSERT_EQ(test, ret, 0);
	dmabuf.size = required_span - 1;
	KUNIT_EXPECT_EQ(test, rk_mpp_av1_build_afbc_config(job, &job->reg_builder.image, &config),
			-ERANGE);
	dmabuf.size = required_span;
	KUNIT_ASSERT_EQ(test,
			rk_mpp_av1_build_afbc_config(
				job, &job->reg_builder.image, &config), 0);

	binding.offset = 0x100;
	regs[RK_MPP_AV1_AFBC_OUTPUT_WORD] =
		lower_32_bits(import.iova + binding.offset);
	dmabuf.size = binding.offset + required_span;
	KUNIT_ASSERT_EQ(test,
			rk_mpp_av1_build_afbc_config(
				job, &job->reg_builder.image, &config), 0);
	KUNIT_EXPECT_EQ(test, config.header_base, 0x80000100U);
	KUNIT_EXPECT_EQ(test, config.payload_base, 0x80020a00U);
	binding.offset = 0;
	regs[RK_MPP_AV1_AFBC_OUTPUT_WORD] = lower_32_bits(import.iova);

	regs[RK_MPP_AV1_BIT_DEPTH_WORD] = BIT(4);
	dmabuf.size = SZ_8M;
	KUNIT_ASSERT_EQ(test,
			rk_mpp_av1_build_afbc_config(
				job, &job->reg_builder.image, &config), 0);
	KUNIT_EXPECT_EQ(test, config.format, 3U);
	KUNIT_EXPECT_EQ(test, config.input_stride, 3852U);
	ret = rk_mpp_av1_afbc_required_span(1926, 1084,
					    RK_MPP_AV1_AFBC_10BIT_BPP,
					    0x20900, &required_span);
	KUNIT_ASSERT_EQ(test, ret, 0);
	dmabuf.size = required_span - 1;
	KUNIT_EXPECT_EQ(test, rk_mpp_av1_build_afbc_config(job, &job->reg_builder.image, &config),
			-ERANGE);
	dmabuf.size = required_span;
	KUNIT_ASSERT_EQ(test,
			rk_mpp_av1_build_afbc_config(
				job, &job->reg_builder.image, &config), 0);

	job->reg_builder.image.binding_count = 0;
	KUNIT_EXPECT_EQ(test, rk_mpp_av1_build_afbc_config(job, &job->reg_builder.image, &config),
			-ERANGE);
	job->reg_builder.image.binding_count = 1;

	dmabuf.size = 0x20900;
	KUNIT_EXPECT_EQ(test, rk_mpp_av1_build_afbc_config(job, &job->reg_builder.image, &config),
			-ERANGE);
	dmabuf.size = SZ_8M;

	regs[RK_MPP_AV1_AFBC_OUTPUT_WORD]++;
	KUNIT_EXPECT_EQ(test, rk_mpp_av1_build_afbc_config(job, &job->reg_builder.image, &config),
			-EINVAL);
	regs[RK_MPP_AV1_AFBC_OUTPUT_WORD]--;

	/* Floor-before-align must remain distinguishable from DIV_ROUND_UP. */
	regs[RK_MPP_AV1_DIMENSIONS_WORD] = (4U << 19) | (1U << 6);
	regs[RK_MPP_AV1_BIT_DEPTH_WORD] = 0;
	regs[RK_MPP_AV1_PADDING_WORD] = (12U << 20) | (13U << 28);
	KUNIT_ASSERT_EQ(test,
			rk_mpp_av1_build_afbc_config(
				job, &job->reg_builder.image, &config), 0);
	KUNIT_EXPECT_EQ(test, config.payload_base, 0x80000080U);

	regs[RK_MPP_AV1_PP_CONFIG_WORD] = 0;
	KUNIT_ASSERT_EQ(test,
			rk_mpp_av1_build_afbc_config(
				job, &job->reg_builder.image, &config), 0);
	KUNIT_EXPECT_FALSE(test, config.enabled);

	/* Re-arm the tile bit so the truncated image below is disabled by
	 * the reg-word bounds gate alone, not by the zeroed PP config left
	 * over from the previous case.
	 */
	regs[RK_MPP_AV1_PP_CONFIG_WORD] = RK_MPP_AV1_PP_TILE_16X16;
	job->reg_builder.image.reg_words = 320;
	job->reg_builder.image.reg_bytes = 320 * sizeof(*regs);
	KUNIT_ASSERT_EQ(test,
			rk_mpp_av1_build_afbc_config(
				job, &job->reg_builder.image, &config), 0);
	KUNIT_EXPECT_FALSE(test, config.enabled);
}

static void rk_mpp_av1_afbc_status_observation_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_hw *hw;
	void __iomem *afbc;
	void __iomem *vcd;
	void *regs;
	void *vcd_regs;
	unsigned long flags;
	bool generation_observed = false;
	bool observed;
	int ret;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	hw->srv = srv;

	regs = kunit_kzalloc(test, RK_MPP_AV1_AFBC_MIN_REG_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	vcd_regs = kunit_kzalloc(test, RK_MPP_AV1_IRQ_BASE + sizeof(u32),
				 GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, vcd_regs);
	afbc = (void __iomem *)regs;
	vcd = (void __iomem *)vcd_regs;
	hw->regs[0] = vcd;
	hw->reg_size[0] = RK_MPP_AV1_IRQ_BASE + sizeof(u32);
	hw->regs[RK_MPP_AV1_AFBC_REGION] = afbc;
	hw->reg_size[RK_MPP_AV1_AFBC_REGION] =
		RK_MPP_AV1_AFBC_MIN_REG_SIZE;
	hw->regs_live_count = 1;

	writel(RK_MPP_AV1_AFBC_CONTROL_STREAMS,
	       afbc + RK_MPP_AV1_AFBC_CONTROL);
	writel(BIT(0), afbc + RK_MPP_AV1_AFBC_ACKNOWLEDGE);
	raw_spin_lock_irqsave(&hw->aux_lock, flags);
	observed = rk_mpp_av1_afbc_ack_locked(hw,
					      &generation_observed);
	raw_spin_unlock_irqrestore(&hw->aux_lock, flags);
	KUNIT_EXPECT_TRUE(test, observed);
	KUNIT_EXPECT_FALSE(test, generation_observed);
	KUNIT_EXPECT_EQ(test,
			atomic_read(&srv->av1_afbc_prestart_status_count), 1);
	KUNIT_EXPECT_EQ(test, hw->av1_afbc_status_generation, 0ULL);

	writel(0, afbc + RK_MPP_AV1_AFBC_ACKNOWLEDGE);
	hw->av1_afbc_armed_generation = 5;
	hw->av1_start_ns = 1;
	writel(BIT(0), afbc + RK_MPP_AV1_AFBC_ACKNOWLEDGE);
	raw_spin_lock_irqsave(&hw->aux_lock, flags);
	observed = rk_mpp_av1_afbc_ack_locked(hw,
					      &generation_observed);
	raw_spin_unlock_irqrestore(&hw->aux_lock, flags);
	KUNIT_EXPECT_TRUE(test, observed);
	KUNIT_EXPECT_TRUE(test, generation_observed);
	KUNIT_EXPECT_EQ(test, hw->av1_afbc_status_generation, 5ULL);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->av1_afbc_before_vcd_count), 1);

	writel(0, afbc + RK_MPP_AV1_AFBC_ACKNOWLEDGE);
	generation_observed = false;
	raw_spin_lock_irqsave(&hw->aux_lock, flags);
	observed = rk_mpp_av1_afbc_ack_locked(hw,
					      &generation_observed);
	raw_spin_unlock_irqrestore(&hw->aux_lock, flags);
	KUNIT_EXPECT_FALSE(test, observed);
	KUNIT_EXPECT_TRUE(test, generation_observed);

	hw->av1_afbc_armed_generation = 0;
	hw->av1_afbc_status_generation = 0;
	hw->av1_start_ns = 0;
	writel(0, afbc + RK_MPP_AV1_AFBC_ACKNOWLEDGE);
	mutex_lock(&hw->run_lock);
	ret = rk_mpp_av1_publish_and_start(hw, 6, true, 0x1234);
	mutex_unlock(&hw->run_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, hw->av1_afbc_armed_generation, 6ULL);
	KUNIT_EXPECT_EQ(test, readl(vcd + RK_MPP_AV1_IRQ_BASE), 0x1234U);

	hw->av1_afbc_armed_generation = 0;
	hw->av1_afbc_status_generation = 0;
	hw->av1_start_ns = 0;
	writel(0, vcd + RK_MPP_AV1_IRQ_BASE);
	writel(BIT(0), afbc + RK_MPP_AV1_AFBC_ACKNOWLEDGE);
	mutex_lock(&hw->run_lock);
	ret = rk_mpp_av1_publish_and_start(hw, 7, true, 0x5678);
	mutex_unlock(&hw->run_lock);
	KUNIT_EXPECT_EQ(test, ret, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, readl(vcd + RK_MPP_AV1_IRQ_BASE), 0U);
	KUNIT_EXPECT_EQ(test,
			atomic_read(&srv->av1_afbc_stale_status_timeout_count),
			1);
}

static void rk_mpp_hw_id_kunit(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, rk_mpp_validate_hw_id(false, 0, 0), 0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_hw_id(false, 0, 0xdeadbeef), 0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_hw_id(true, 0,
					      RK_MPP_RKVENC2_HW_ID),
			-ENODEV);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_hw_id(true, RK_MPP_RKVENC2_HW_ID,
					      RK_MPP_RKVDEC2_HW_ID),
			-ENODEV);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_hw_id(true, RK_MPP_RKVENC2_HW_ID,
					      RK_MPP_RKVENC2_HW_ID),
			0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_hw_id(true, RK_MPP_RKVDEC2_HW_ID,
					      RK_MPP_RKVDEC2_HW_ID),
			0);
	KUNIT_EXPECT_EQ(test, (u32)RK_MPP_AV1_HW_ID, 0x80019000U);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_hw_id(true, RK_MPP_AV1_HW_ID,
					      RK_MPP_AV1_HW_ID),
			0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_hw_id(true, RK_MPP_AV1_HW_ID,
					      RK_MPP_RKVDEC2_HW_ID),
			-ENODEV);
}

static void rk_mpp_core_topology_kunit(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_core_topology(false, false, false, 0),
			0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_core_topology(true, false, false, 0),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_core_topology(true, true, false, 0),
			0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_core_topology(true, true, true, 0),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_core_topology(true, true, true, 0x00000001),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_core_topology(true, true, true, 0x00010000),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_core_topology(true, true, true, 0x00030003),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_core_topology(true, true, true, 0x00040004),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_core_topology(true, true, true, 0x00010001),
			0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_core_topology(true, true, true, 0x00020002),
			0);
}

static void rk_mpp_core_identity_kunit(struct kunit *test)
{
	static struct device_node ccu0;
	static struct device_node ccu1;
	struct rk_mpp_hw_match enc_match = {
		.type = RK_MPP_DEVICE_RKVENC,
	};
	struct rk_mpp_hw_match dec_match = {
		.type = RK_MPP_DEVICE_RKVDEC,
		.requires_core_mask = true,
	};
	struct rk_mpp_service *srv;
	struct rk_mpp_hw *enc0;
	struct rk_mpp_hw *enc2;
	struct rk_mpp_hw *dec0;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	enc0 = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, enc0);
	enc2 = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, enc2);
	dec0 = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, dec0);

	enc0->match = &enc_match;
	enc0->core_id = 0;
	enc2->match = &enc_match;
	enc2->core_id = 2;
	dec0->match = &dec_match;
	dec0->ccu_node = &ccu0;
	dec0->core_id = 0;
	dec0->core_mask = 0x00010001;
	INIT_LIST_HEAD(&srv->hw_list);
	INIT_LIST_HEAD(&enc0->link);
	INIT_LIST_HEAD(&enc2->link);
	INIT_LIST_HEAD(&dec0->link);
	list_add_tail(&enc0->link, &srv->hw_list);
	list_add_tail(&enc2->link, &srv->hw_list);

	KUNIT_EXPECT_EQ(test,
			rk_mpp_alloc_core_id_locked(srv, &enc_match, -ENODEV),
			1);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_alloc_core_id_locked(srv, &enc_match, 2),
			-EEXIST);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_alloc_core_id_locked(srv, &enc_match,
						    RK_MPP_CORE_COUNTER_COUNT),
			-ERANGE);

	list_add_tail(&dec0->link, &srv->hw_list);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_alloc_core_id_locked(srv, &enc_match, 1), 1);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_core_mask_locked(srv, &dec_match,
							 &ccu0, 0x00010001),
			-EEXIST);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_core_mask_locked(srv, &dec_match,
							 &ccu0, 0x00020002),
			0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_core_mask_locked(srv, &dec_match,
							 &ccu1, 0x00010001),
			0);
}

static void rk_mpp_init_trans_table_kunit(struct kunit *test)
{
	u16 entries[] = { 7, 1024, U16_MAX };
	struct rk_mpp_service *srv;
	struct rk_mpp_session session = {
		.trans_count = 9,
	};
	struct mpp_request req = {
		.cmd = MPP_CMD_INIT_TRANS_TABLE,
		.size = sizeof(entries),
	};
	struct rk_mpp_batch_state batch = {
		.cur_job = (struct rk_mpp_job *)0x1,
	};
	int ret;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	session.srv = srv;
	memset(session.trans_table, 0xa5, sizeof(session.trans_table));
	mutex_init(&session.lock);
	req.data = rk_mpp_kunit_user_payload(test, entries, sizeof(entries));
	KUNIT_ASSERT_NOT_NULL(test, req.data);

	ret = rk_mpp_process_request(&session, &req, &batch);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_PTR_EQ(test, batch.cur_job, NULL);
	KUNIT_EXPECT_EQ(test, session.trans_count, (u32)ARRAY_SIZE(entries));
	KUNIT_EXPECT_EQ(test, session.trans_table[0], entries[0]);
	KUNIT_EXPECT_EQ(test, session.trans_table[1], entries[1]);
	KUNIT_EXPECT_EQ(test, session.trans_table[2], entries[2]);

	req.size = sizeof(session.trans_table) + 1;
	session.trans_count = 3;
	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(&session, &req, NULL),
			-ENOMEM);
	KUNIT_EXPECT_EQ(test, session.trans_count, 3U);

	req.size = 1;
	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(&session, &req, NULL),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, session.trans_count, 3U);

	req.size = sizeof(u16);
	req.data = (void __user *)TASK_SIZE;
	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(&session, &req, NULL),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, session.trans_count, 3U);

	req.size = 0;
	req.data = NULL;
	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(&session, &req, NULL), 0);
	KUNIT_EXPECT_EQ(test, session.trans_count, 0U);
}

static void rk_mpp_reg_offsets_kunit(struct kunit *test)
{
	struct rk_mpp_reg_offset offsets[] = {
		{ .index = 1, .offset = 4 },
		{ .index = 1, .offset = 8 },
		{ .index = 3, .offset = 0x20 },
	};
	struct rk_mpp_job *job;
	struct rk_mpp_job_req job_req = {
		.req = {
			.cmd = MPP_CMD_SET_REG_ADDR_OFFSET,
			.size = sizeof(offsets),
		},
		.payload = offsets,
	};

	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	/* The overflow rejection reports through the job's activation. */
	rk_mpp_activation_init(job);

	KUNIT_EXPECT_EQ(test, rk_mpp_job_store_reg_offsets(job, &job_req), 0);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.offset_count,
			(u32)ARRAY_SIZE(offsets));
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.offsets[0].index, 1U);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.offsets[0].offset, 4U);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.offsets[2].index, 3U);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.offsets[2].offset, 0x20U);

	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_reg_offsets(job), 0);
	KUNIT_ASSERT_NOT_NULL(test, job->reg_builder.image.regs);
	KUNIT_EXPECT_TRUE(test, job->reg_builder.image.reg_words >= 4);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.regs[1], 12U);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.regs[3], 0x20U);

	job->reg_builder.image.regs[1] = U32_MAX;
	job->reg_builder.image.offsets[0] = (struct rk_mpp_reg_offset) {
		.index = 1,
		.offset = 1,
	};
	job->reg_builder.image.offset_count = 1;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_reg_offsets(job), -EOVERFLOW);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.regs[1], U32_MAX);
	kfree(job->reg_builder.image.regs);
	memset(job, 0, sizeof(*job));
	rk_mpp_activation_init(job);

	job_req.req.size = 0;
	job_req.payload = NULL;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_store_reg_offsets(job, &job_req), 0);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.offset_count, 0U);

	job_req.req.size = sizeof(offsets) - 1;
	job_req.payload = offsets;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_store_reg_offsets(job, &job_req),
			-EINVAL);

	job_req.req.size = sizeof(offsets[0]);
	job_req.payload = NULL;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_store_reg_offsets(job, &job_req),
			-EINVAL);

	job->reg_builder.image.offset_count = RK_MPP_MAX_REG_TRANS_NUM;
	job_req.payload = offsets;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_store_reg_offsets(job, &job_req),
			-EINVAL);
}

static void rk_mpp_reg_offset_dma_bounds_kunit(struct kunit *test)
{
	struct rk_mpp_import import = {};
	struct rk_mpp_job *job;
	struct dma_buf *dmabuf;

	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_mpp_activation_init(job);
	job->client_type = RK_MPP_DEVICE_RKVENC;
	job->reg_builder.image.regs =
		kunit_kcalloc(test, RK_MPP_RKVENC_BS_TOP_WORD + 2,
			      sizeof(*job->reg_builder.image.regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job->reg_builder.image.regs);
	job->reg_builder.image.reg_words = RK_MPP_RKVENC_BS_TOP_WORD + 2;
	job->reg_builder.image.reg_bytes = job->reg_builder.image.reg_words *
				    sizeof(*job->reg_builder.image.regs);
	job->reg_builder.image.bindings =
		kunit_kcalloc(test, RK_MPP_MAX_REG_TRANS_NUM,
			      sizeof(*job->reg_builder.image.bindings), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job->reg_builder.image.bindings);

	dmabuf = kunit_kzalloc(test, sizeof(*dmabuf), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dmabuf);
	dmabuf->size = 0x1000;
	import.dmabuf = dmabuf;
	import.iova = 0xffffe000;
	job->reg_builder.image.bindings[0].index = RK_MPP_RKVENC_BS_TOP_WORD;
	job->reg_builder.image.bindings[0].offset = 0x100;
	job->reg_builder.image.bindings[0].import = &import;
	job->reg_builder.image.binding_count = 1;
	job->reg_builder.image.offsets[0].index = RK_MPP_RKVENC_BS_TOP_WORD;
	job->reg_builder.image.offsets[0].offset = 0xef0;
	job->reg_builder.image.offset_count = 1;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_reg_offsets(job), 0);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.bindings[0].offset, 0xff0U);
	KUNIT_EXPECT_EQ(test,
			job->reg_builder.image.regs[RK_MPP_RKVENC_BS_TOP_WORD],
			0xffffeff0U);

	/*
	 * 0xff0 + 0x10 is exactly the end of the mapping: the end-exclusive
	 * limit pointer libmpp has programmed on register 172 since 2021.
	 */
	job->reg_builder.image.offsets[0].offset = 0x10;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_reg_offsets(job), 0);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.bindings[0].offset, 0x1000U);
	KUNIT_EXPECT_EQ(test,
			job->reg_builder.image.regs[RK_MPP_RKVENC_BS_TOP_WORD],
			0xfffff000U);

	/* The adjacent bitstream-bottom register is an ordinary address. */
	job->reg_builder.image.fail_index = -1;
	job->reg_builder.image.bindings[0].index = RK_MPP_RKVENC_BS_TOP_WORD + 1;
	job->reg_builder.image.bindings[0].offset = 0xff0;
	job->reg_builder.image.offsets[0].index = RK_MPP_RKVENC_BS_TOP_WORD + 1;
	job->reg_builder.image.offsets[0].offset = 0x10;
	job->reg_builder.image.regs[RK_MPP_RKVENC_BS_TOP_WORD + 1] = 0xffffeff0U;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_reg_offsets(job), -ERANGE);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.fail_index,
			RK_MPP_RKVENC_BS_TOP_WORD + 1);

	/* One byte past it is rejected, and names the register. */
	job->reg_builder.image.fail_index = -1;
	job->reg_builder.image.bindings[0].index = RK_MPP_RKVENC_BS_TOP_WORD;
	job->reg_builder.image.bindings[0].offset = 0xff0;
	job->reg_builder.image.offsets[0].index = RK_MPP_RKVENC_BS_TOP_WORD;
	job->reg_builder.image.regs[RK_MPP_RKVENC_BS_TOP_WORD] = 0xffffeff0U;
	job->reg_builder.image.offsets[0].offset = 0x11;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_reg_offsets(job), -ERANGE);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.bindings[0].offset, 0xff0U);
	KUNIT_EXPECT_EQ(test,
			job->reg_builder.image.regs[RK_MPP_RKVENC_BS_TOP_WORD],
			0xffffeff0U);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.fail_index,
			RK_MPP_RKVENC_BS_TOP_WORD);

	/* The first rejected index wins over any later one. */
	job->reg_builder.image.fail_index = 7;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_reg_offsets(job), -ERANGE);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.fail_index, 7);

	dmabuf->size = 2;
	import.iova = U32_MAX;
	job->reg_builder.image.fail_index = -1;
	job->reg_builder.image.bindings[0].offset = 0;
	job->reg_builder.image.offsets[0].offset = 1;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_reg_offsets(job), -EOVERFLOW);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.bindings[0].offset, 0U);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.fail_index,
			RK_MPP_RKVENC_BS_TOP_WORD);
}

static void rk_mpp_request_check_reg_span_kunit(struct kunit *test)
{
	struct mpp_request req = {};

	KUNIT_EXPECT_EQ(test, rk_mpp_request_check_reg_span(&req), 0);

	req.offset = RK_MPP_MAX_REG_IMAGE_BYTES + 1;
	req.size = 0;
	KUNIT_EXPECT_EQ(test, rk_mpp_request_check_reg_span(&req), 0);

	req.offset = 0;
	req.size = RK_MPP_MAX_REG_IMAGE_BYTES;
	KUNIT_EXPECT_EQ(test, rk_mpp_request_check_reg_span(&req), 0);

	req.offset = RK_MPP_MAX_REG_IMAGE_BYTES - 4;
	req.size = 4;
	KUNIT_EXPECT_EQ(test, rk_mpp_request_check_reg_span(&req), 0);

	req.offset = RK_MPP_MAX_REG_IMAGE_BYTES - 4;
	req.size = 5;
	KUNIT_EXPECT_EQ(test, rk_mpp_request_check_reg_span(&req), -ENOMEM);

	req.offset = RK_MPP_MAX_REG_IMAGE_BYTES;
	req.size = 1;
	KUNIT_EXPECT_EQ(test, rk_mpp_request_check_reg_span(&req), -ENOMEM);

	req.offset = RK_MPP_MAX_REG_IMAGE_BYTES + 1;
	req.size = 1;
	KUNIT_EXPECT_EQ(test, rk_mpp_request_check_reg_span(&req), -ENOMEM);
}

static void rk_mpp_request_check_rkvdec_perf_span_kunit(struct kunit *test)
{
	struct mpp_request req = {};
	u32 max_size = RK_MPP_RKVDEC_PERF_SEL_NUM * sizeof(u32);

	KUNIT_EXPECT_EQ(test, rk_mpp_request_check_rkvdec_perf_span(&req), 0);

	req.offset = RK_MPP_RKVDEC_PERF_SEL_OFFSET - 4;
	req.size = 4;
	KUNIT_EXPECT_EQ(test, rk_mpp_request_check_rkvdec_perf_span(&req),
			-EINVAL);

	req.offset = RK_MPP_RKVDEC_PERF_SEL_OFFSET;
	req.size = 4;
	KUNIT_EXPECT_EQ(test, rk_mpp_request_check_rkvdec_perf_span(&req), 0);

	req.offset = RK_MPP_RKVDEC_PERF_SEL_OFFSET + max_size - 4;
	req.size = 4;
	KUNIT_EXPECT_EQ(test, rk_mpp_request_check_rkvdec_perf_span(&req), 0);

	req.offset = RK_MPP_RKVDEC_PERF_SEL_OFFSET + max_size;
	req.size = 4;
	KUNIT_EXPECT_EQ(test, rk_mpp_request_check_rkvdec_perf_span(&req),
			-ENOMEM);

	req.offset = RK_MPP_RKVDEC_PERF_SEL_OFFSET + 1;
	req.size = 4;
	KUNIT_EXPECT_EQ(test, rk_mpp_request_check_rkvdec_perf_span(&req),
			-EINVAL);

	req.offset = RK_MPP_RKVDEC_PERF_SEL_OFFSET;
	req.size = 5;
	KUNIT_EXPECT_EQ(test, rk_mpp_request_check_rkvdec_perf_span(&req),
			-EINVAL);
}

static void rk_mpp_rkvdec2_ccu_timeout_threshold_kunit(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_ccu_timeout_threshold(0, 0, 0),
			(u32)RK_MPP_RKVDEC_CCU_TIMEOUT_20MS);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_ccu_timeout_threshold(1919, 1080, 8),
			(u32)RK_MPP_RKVDEC_CCU_TIMEOUT_20MS);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_ccu_timeout_threshold(1920, 1080, 8),
			(u32)RK_MPP_RKVDEC_CCU_TIMEOUT_50MS);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_ccu_timeout_threshold(4095, 2304, 8),
			(u32)RK_MPP_RKVDEC_CCU_TIMEOUT_50MS);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_ccu_timeout_threshold(4096, 2304, 8),
			(u32)RK_MPP_RKVDEC_CCU_TIMEOUT_100MS);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_ccu_timeout_threshold(1280, 720, 10),
			(u32)RK_MPP_RKVDEC_CCU_TIMEOUT_20MS);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvdec2_ccu_timeout_threshold(U32_MAX, U32_MAX,
							     U32_MAX),
			(u32)RK_MPP_RKVDEC_CCU_TIMEOUT_100MS);
}

static void rk_mpp_rkvdec2_ccu_mode_kunit(struct kunit *test)
{
	struct rk_mpp_hw *hw;
	struct device_node *ccu_node = (struct device_node *)test;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_normalize_ccu_mode(0),
			(u32)RK_MPP_RKVDEC_CCU_MODE_SOFT);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvdec2_normalize_ccu_mode(RK_MPP_RKVDEC_CCU_MODE_SOFT),
			(u32)RK_MPP_RKVDEC_CCU_MODE_SOFT);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvdec2_normalize_ccu_mode(RK_MPP_RKVDEC_CCU_MODE_HARD),
			(u32)RK_MPP_RKVDEC_CCU_MODE_HARD);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_normalize_ccu_mode(3),
			(u32)RK_MPP_RKVDEC_CCU_MODE_SOFT);

	KUNIT_EXPECT_FALSE(test, rk_mpp_rkvdec2_soft_ccu_enabled(hw));
	KUNIT_EXPECT_FALSE(test, rk_mpp_rkvdec2_hard_ccu_enabled(hw));

	hw->ccu_node = ccu_node;
	hw->rkvdec_ccu_mode = RK_MPP_RKVDEC_CCU_MODE_SOFT;
	KUNIT_EXPECT_TRUE(test, rk_mpp_rkvdec2_soft_ccu_enabled(hw));
	KUNIT_EXPECT_FALSE(test, rk_mpp_rkvdec2_hard_ccu_enabled(hw));

	hw->rkvdec_ccu_mode = RK_MPP_RKVDEC_CCU_MODE_HARD;
	KUNIT_EXPECT_FALSE(test, rk_mpp_rkvdec2_soft_ccu_enabled(hw));
	KUNIT_EXPECT_TRUE(test, rk_mpp_rkvdec2_hard_ccu_enabled(hw));
}

static void rk_mpp_job_hw_available_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct device_node *ccu_node;
	struct device *ccu_dev;
	struct device *core_dev;
	struct rk_mpp_hw *core;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_job *job;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	ccu_node = kunit_kzalloc(test, sizeof(*ccu_node), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_node);
	ccu_dev = kunit_kzalloc(test, sizeof(*ccu_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_dev);
	core_dev = kunit_kzalloc(test, sizeof(*core_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, core_dev);
	core = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, core);
	ccu = rk_mpp_kunit_alloc_hw(test, true);
	KUNIT_ASSERT_NOT_NULL(test, ccu);
	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_mpp_activation_init(job);
	job->reg_builder.state = RK_MPP_REG_BUILDER_SEALED;

	ccu_dev->of_node = ccu_node;
	core->dev = core_dev;
	core->online = true;
	ccu->dev = ccu_dev;
	ccu->online = true;
	job->current_activation->selected_hw = core;
	INIT_LIST_HEAD(&srv->hw_list);
	INIT_LIST_HEAD(&core->link);
	INIT_LIST_HEAD(&ccu->link);
	list_add_tail(&core->link, &srv->hw_list);

	KUNIT_EXPECT_TRUE(test, rk_mpp_job_hw_available_locked(srv, job));
	core->recovery_failed = true;
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_hw_available_locked(srv, job));
	core->recovery_failed = false;
	core->online = false;
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_hw_available_locked(srv, job));
	core->online = true;
	core->ccu_node = ccu_node;
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_hw_available_locked(srv, job));

	list_add_tail(&ccu->link, &srv->hw_list);
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_hw_available_locked(srv, job));
	ccu->recovery_failed = true;
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_hw_available_locked(srv, job));
	ccu->recovery_failed = false;
	ccu->online = false;
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_hw_available_locked(srv, job));
}

static void rk_mpp_rkvdec2_soft_ccu_program_kunit(struct kunit *test)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_cluster *cluster;
	struct rk_mpp_hw *hw;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_job *job;
	struct rk_mpp_cluster_recovery_result recovery;
	u32 *ccu_regs;
	u32 *core_regs;
	u32 *link;

	cluster = kunit_kzalloc(test, sizeof(*cluster), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cluster);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	ccu = rk_mpp_kunit_alloc_hw(test, true);
	KUNIT_ASSERT_NOT_NULL(test, ccu);
	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_mpp_activation_init(job);
	job->reg_builder.state = RK_MPP_REG_BUILDER_SEALED;
	hw->core_mask = 0x00030000;
	job->current_activation->selected_hw = hw;
	rk_mpp_job_resources(job)->rkvdec_ccu = ccu;
	cluster->coordinator = ccu;
	hw->cluster = cluster;
	ccu->cluster = cluster;

	link = kunit_kcalloc(test, 0x60 / sizeof(*link), sizeof(*link),
			     GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, link);
	ccu_regs = kunit_kcalloc(test,
				 (RK_MPP_RKVDEC_CCU_CORE_ERR_BASE +
				  sizeof(*ccu_regs)) / sizeof(*ccu_regs),
				 sizeof(*ccu_regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_regs);

	hw->regs[RK_MPP_RKVDEC_LINK_REGION] = (void __iomem *)link;
	hw->reg_size[RK_MPP_RKVDEC_LINK_REGION] = 0x60;
	ccu->regs[0] = (void __iomem *)ccu_regs;
	ccu->reg_size[0] = RK_MPP_RKVDEC_CCU_CORE_ERR_BASE + sizeof(*ccu_regs);
	hw->terminally_stopped = true;
	/* Simulate a powered core+coordinator so the MMIO power assertions
	 * (rk_mpp_hw_assert_powered) are satisfied on the arm/start/reset path.
	 */
	atomic_set(&hw->power_count, 1);
	atomic_set(&ccu->power_count, 1);

	/* The submit path holds both run locks across arm -> start. */
	mutex_lock(&hw->run_lock);
	mutex_lock(&ccu->run_lock);
	KUNIT_EXPECT_EQ(test, rk_mpp_cluster_arm_soft_ccu(job), 0);
	KUNIT_EXPECT_EQ(test,
			link[info->irq_base / sizeof(*link)] &
			(RK_MPP_RKVDEC_LINK_CORE_WORK_MODE |
			 RK_MPP_RKVDEC_LINK_CCU_WORK_MODE),
			(u32)(RK_MPP_RKVDEC_LINK_CORE_WORK_MODE |
			      RK_MPP_RKVDEC_LINK_CCU_WORK_MODE));
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_WORK_BASE / sizeof(*ccu_regs)],
			(u32)RK_MPP_RKVDEC_CCU_WORK_EN);
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_WORK_MODE_BASE / sizeof(*ccu_regs)],
			(u32)RK_MPP_RKVDEC_CCU_WORK_MODE);
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_CORE_WORK_BASE / sizeof(*ccu_regs)],
			hw->core_mask);
	/* Arming must not mark the core started: CORE_STA stays clear. */
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_CORE_STA_BASE / sizeof(*ccu_regs)],
			0U);

	core_regs = kunit_kcalloc(test, 0x60 / sizeof(*core_regs),
				  sizeof(*core_regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, core_regs);
	hw->regs[0] = (void __iomem *)core_regs;
	hw->reg_size[0] = 0x60;
	hw->online = true;
	ccu->online = true;
	hw->regs_live_count = 1;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvdec2_publish_and_start_core(job, 1, 0x100), 0);
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_CORE_STA_BASE / sizeof(*ccu_regs)],
			hw->core_mask);
	KUNIT_EXPECT_EQ(test,
			core_regs[RK_MPP_RKVDEC_START_BASE / sizeof(*core_regs)],
			0x100U | RK_MPP_RKVDEC_START_EN);
	mutex_unlock(&ccu->run_lock);
	mutex_unlock(&hw->run_lock);

	mutex_lock(&hw->run_lock);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvdec2_reset_soft_ccu_job(job, &recovery), 0);
	mutex_unlock(&hw->run_lock);
	KUNIT_EXPECT_EQ(test, recovery.reset_effect,
			(enum rk_mpp_reset_effect)
			RK_MPP_RESET_TERMINALLY_ISOLATED);
	KUNIT_EXPECT_TRUE(test, recovery.quiesced);
	KUNIT_EXPECT_FALSE(test, recovery.reusable);
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_CORE_ERR_BASE / sizeof(*ccu_regs)],
			0U);
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE / sizeof(*ccu_regs)],
			hw->core_mask & RK_MPP_RKVDEC_CCU_CORE_RW_MASK);

	hw->core_mask = 0;
	mutex_lock(&ccu->run_lock);
	KUNIT_EXPECT_EQ(test, rk_mpp_cluster_arm_soft_ccu(job), -EINVAL);
	mutex_unlock(&ccu->run_lock);
}

static void rk_mpp_rkvdec2_hard_ccu_dma_domain_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct device_node *ccu_node;
	struct rk_mpp_hw *core0;
	struct rk_mpp_hw *core1;
	struct iommu_domain *domain0;
	struct iommu_domain *domain1;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	ccu_node = kunit_kzalloc(test, sizeof(*ccu_node), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_node);
	core0 = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, core0);
	core1 = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, core1);
	domain0 = kunit_kzalloc(test, sizeof(*domain0), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, domain0);
	domain1 = kunit_kzalloc(test, sizeof(*domain1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, domain1);

	INIT_LIST_HEAD(&srv->hw_list);
	INIT_LIST_HEAD(&core0->link);
	INIT_LIST_HEAD(&core1->link);
	core0->ccu_node = ccu_node;
	core0->rkvdec_ccu_mode = RK_MPP_RKVDEC_CCU_MODE_HARD;
	core0->iommu_domain = domain0;
	core0->online = true;
	core1->ccu_node = ccu_node;
	core1->rkvdec_ccu_mode = RK_MPP_RKVDEC_CCU_MODE_HARD;
	core1->iommu_domain = domain0;
	core1->online = true;
	list_add_tail(&core0->link, &srv->hw_list);
	list_add_tail(&core1->link, &srv->hw_list);

	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_rkvdec2_hard_ccu_dma_ready_locked(srv, core0));
	core1->iommu_domain = domain1;
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_rkvdec2_hard_ccu_dma_ready_locked(srv, core0));
	core1->online = false;
	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_rkvdec2_hard_ccu_dma_ready_locked(srv, core0));
	core1->online = true;
	core0->rkvdec_ccu_mode = RK_MPP_RKVDEC_CCU_MODE_SOFT;
	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_rkvdec2_hard_ccu_dma_ready_locked(srv, core0));
}

static void rk_mpp_rkvdec2_link_info_kunit(struct kunit *test)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;

	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_link_node_size(info),
			(size_t)1024);
	KUNIT_EXPECT_EQ(test, info->table_words, (u16)218);
	KUNIT_EXPECT_EQ(test, info->next_word, (u16)0);
	KUNIT_EXPECT_EQ(test, info->readback_word, (u16)1);
	KUNIT_EXPECT_EQ(test, info->second_en_word, (s16)8);
	KUNIT_EXPECT_EQ(test, info->irq_status_word, (u16)180);
	KUNIT_EXPECT_EQ(test, info->cycle_word, (u16)195);
	KUNIT_EXPECT_EQ(test, info->write_part_count, (u8)6);
	KUNIT_EXPECT_EQ(test, info->read_part_count, (u8)2);

	KUNIT_EXPECT_EQ(test, info->write_parts[0].table_word, (u16)4);
	KUNIT_EXPECT_EQ(test, info->write_parts[0].reg_word, (u16)8);
	KUNIT_EXPECT_EQ(test, info->write_parts[0].word_count, (u16)28);
	KUNIT_EXPECT_EQ(test, info->write_parts[5].table_word, (u16)164);
	KUNIT_EXPECT_EQ(test, info->write_parts[5].reg_word, (u16)256);
	KUNIT_EXPECT_EQ(test, info->write_parts[5].word_count, (u16)16);
	KUNIT_EXPECT_EQ(test, info->read_parts[1].table_word, (u16)190);
	KUNIT_EXPECT_EQ(test, info->read_parts[1].reg_word, (u16)258);
	KUNIT_EXPECT_EQ(test, info->read_parts[1].word_count, (u16)28);

	KUNIT_EXPECT_EQ(test, info->irq_base, 0x00U);
	KUNIT_EXPECT_EQ(test, info->err_mask, 0xf0U);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvdec2_decoded_length(0x2000, 0x1000),
			0x00400000U);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_decoded_length(0, 1),
			0xfffffc00U);
}

static void rk_mpp_rkvdec2_vp9_translate_validate_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session session = {
		.client_type = RK_MPP_DEVICE_RKVDEC,
	};
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *job;
	struct rk_mpp_import *import;
	struct rk_mpp_kunit_vp9_cleanup *cleanup;
	struct dma_buf *dmabuf = NULL;
	struct device *dev;
	u32 raw_vp9_160;
	u32 raw_vp9_162;
	u32 raw_h264_only_173;
	int fd;
	int ret;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	session.srv = srv;
	dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_mpp_activation_init(job);
	job->reg_builder.image.regs = kunit_kcalloc(test, 200, sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job->reg_builder.image.regs);
	fd = rk_mpp_kunit_dmabuf_fd(test, PAGE_SIZE, &dmabuf);
	KUNIT_ASSERT_GT(test, fd, 0);
	KUNIT_ASSERT_NOT_NULL(test, dmabuf);

	device_initialize(dev);
	dev->release = rk_mpp_kunit_device_release;
	ret = kunit_add_action_or_reset(test, rk_mpp_kunit_put_device, dev);
	KUNIT_ASSERT_EQ(test, ret, 0);
	import = kzalloc(sizeof(*import), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, import);
	cleanup = kunit_kzalloc(test, sizeof(*cleanup), GFP_KERNEL);
	if (!cleanup) {
		kfree(import);
		KUNIT_FAIL_AND_ABORT(test, "failed to allocate VP9 cleanup");
	}
	raw_vp9_160 = fd | (4 << 10);
	raw_vp9_162 = fd | (8 << 10);
	raw_h264_only_173 = fd | (12 << 10);
	mutex_init(&session.lock);
	mutex_init(&session.explicit_map_lock);
	INIT_LIST_HEAD(&session.imports);
	job->session = &session;
	job->client_type = RK_MPP_DEVICE_RKVDEC;
	job->current_activation->selected_hw = hw;
	job->req_cnt = 1;
	hw->dev = dev;
	hw->irq = 42;
	hw->regs[0] = (void __iomem *)0x1;
	hw->reg_size[0] = RK_MPP_RKVDEC_INT_STA_BASE + sizeof(u32);

	import->fd = fd;
	import->srv = srv;
	import->dev = get_device(dev);
	import->dmabuf = dmabuf;
	import->iova = 0x80000000;
	refcount_set(&import->refs, 1);
	atomic_set(&srv->import_count, 1);
	INIT_LIST_HEAD(&import->link);
	cleanup->job = job;
	cleanup->import = import;
	kunit_remove_action(test, rk_mpp_kunit_dma_buf_put, dmabuf);
	ret = kunit_add_action_or_reset(test, rk_mpp_kunit_vp9_cleanup,
					cleanup);
	KUNIT_ASSERT_EQ(test, ret, 0);
	list_add_tail(&import->link, &session.imports);

	job->reg_builder.image.reg_words = 200;
	job->reg_builder.image.reg_bytes = 200 * sizeof(u32);
	job->reg_builder.image.regs[RK_MPP_RKVDEC_REG_FMT] = RK_MPP_RKVDEC_FMT_VP9D;
	job->reg_builder.image.regs[160] = raw_vp9_160;
	job->reg_builder.image.regs[162] = raw_vp9_162;
	job->reg_builder.image.regs[173] = raw_h264_only_173;
	job->reg_builder.image.read_req_count = 1;
	job->reg_builder.image.read_reqs[0].cmd = MPP_CMD_SET_REG_READ;
	job->reg_builder.image.read_reqs[0].offset = RK_MPP_RKVDEC_INT_STA_BASE;
	job->reg_builder.image.read_reqs[0].size = sizeof(u32);
	job->reqs[0].req.cmd = MPP_CMD_SET_REG_WRITE;
	job->reqs[0].req.offset = RK_MPP_RKVDEC_START_BASE;
	job->reqs[0].req.size = sizeof(u32);

	ret = rk_mpp_job_translate_reg_image(job);
	if (job->reg_builder.image.bindings) {
		int action_ret;

		action_ret =
			kunit_add_action_or_reset(test, rk_mpp_kunit_kfree,
						  job->reg_builder.image.bindings);
		KUNIT_ASSERT_EQ(test, action_ret, 0);
	}
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_NOT_NULL(test, job->reg_builder.image.bindings);
	KUNIT_EXPECT_TRUE(test, job->reg_builder.image.translated);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.regs[160], 0x80000004U);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.regs[162], 0x80000008U);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.regs[173], raw_h264_only_173);
	KUNIT_EXPECT_EQ(test, job->import_count, 1U);
	KUNIT_EXPECT_PTR_EQ(test, job->imports[0], import);
	KUNIT_EXPECT_EQ(test, refcount_read(&import->refs), 2);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvdec2_validate(job,
						 &job->reg_builder.image),
			0);

	job->reg_builder.image.translated = false;
	job->reg_builder.image.regs[RK_MPP_RKVDEC_REG_FMT] =
		ARRAY_SIZE(rk_mpp_rkvdec_tables);
	KUNIT_EXPECT_EQ(test, rk_mpp_job_translate_reg_image(job), -EINVAL);

	kunit_release_action(test, rk_mpp_kunit_vp9_cleanup, cleanup);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->import_count), 0);
}

static u32 rk_mpp_kunit_hw_word(const struct rk_mpp_hw *hw, u32 region,
				u32 word)
{
	return readl(hw->regs[region] + word * sizeof(u32));
}

/*
 * A register file that still holds another job's values must not leak them
 * into the words the kernel validated: whatever the write spans leave out is
 * programmed from the image instead.
 */
static void rk_mpp_job_write_regs_owned_words_kunit(struct kunit *test)
{
	const u32 mmio_words = RK_MPP_RKVENC2_MIN_REG_SIZE / sizeof(u32);
	const u32 cache_words = RK_MPP_AV1_CACHE_MIN_REG_SIZE / sizeof(u32);
	const u32 image_words = 512;
	const u32 stale = 0xdeadbeef;
	const struct rk_mpp_trans_table *table;
	struct rk_mpp_reg_image *image;
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *job;
	u32 *cache_image;
	u32 *cache_mmio;
	u32 *regs;
	u32 *mmio;
	u32 start_value = 0;
	bool start_seen = false;
	u32 i;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	mmio = kunit_kcalloc(test, mmio_words, sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, mmio);
	cache_mmio = kunit_kcalloc(test, cache_words, sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cache_mmio);
	regs = kunit_kcalloc(test, image_words, sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	cache_image = kunit_kcalloc(test, cache_words, sizeof(u32),
				    GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cache_image);

	rk_mpp_activation_init(job);
	job->current_activation->selected_hw = hw;
	image = &job->reg_builder.image;
	image->regs = regs;
	hw->regs[0] = (void __iomem *)mmio;
	atomic_set(&hw->power_count, 1);

	/* RKVDEC2: only the start word is sent, and the image ends there. */
	job->client_type = RK_MPP_DEVICE_RKVDEC;
	hw->reg_size[0] = RK_MPP_RKVDEC2_MIN_REG_SIZE;
	memset32(mmio, stale, mmio_words);
	image->reg_words = RK_MPP_RKVDEC_START_BASE / sizeof(u32) + 1;
	image->reg_bytes = image->reg_words * sizeof(u32);
	regs[RK_MPP_RKVDEC_START_BASE / sizeof(u32)] = RK_MPP_RKVDEC_START_EN;
	job->req_cnt = 1;
	job->reqs[0].req.cmd = MPP_CMD_SET_REG_WRITE;
	job->reqs[0].req.offset = RK_MPP_RKVDEC_START_BASE;
	job->reqs[0].req.size = sizeof(u32);

	KUNIT_ASSERT_EQ(test,
			rk_mpp_job_write_regs(job, image,
					      RK_MPP_RKVDEC_START_BASE,
					      &start_value, &start_seen), 0);
	KUNIT_EXPECT_TRUE(test, start_seen);
	KUNIT_EXPECT_EQ(test, start_value, (u32)RK_MPP_RKVDEC_START_EN);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0, RK_MPP_RKVDEC_START_BASE /
					     sizeof(u32)), stale);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0, RK_MPP_RKVDEC_REG_FMT), 0U);
	table = &rk_mpp_rkvdec_tables[RK_MPP_RKVDEC_FMT_H265D];
	for (i = 0; i < table->count; i++)
		KUNIT_EXPECT_EQ(test,
				rk_mpp_kunit_hw_word(hw, 0, table->regs[i]),
				0U);
	/* Neither a VP9-only address word nor a plain parameter is scrubbed. */
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 0, 160), stale);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 0, 64), stale);

	/*
	 * RKVDEC2: the selector, a validated address and a custom-table word
	 * sit in the image but outside every span; one address is sent.
	 */
	memset32(mmio, stale, mmio_words);
	image->reg_words = 200;
	image->reg_bytes = image->reg_words * sizeof(u32);
	regs[RK_MPP_RKVDEC_REG_FMT] = RK_MPP_RKVDEC_FMT_VP9D;
	regs[64] = 0x80002000;
	regs[160] = 0x80000004;
	regs[164] = 0x80001000;
	job->trans_table[0] = 64;
	job->trans_count = 1;
	job->req_cnt = 2;
	job->reqs[1].req.cmd = MPP_CMD_SET_REG_WRITE;
	job->reqs[1].req.offset = 164 * sizeof(u32);
	job->reqs[1].req.size = sizeof(u32);

	KUNIT_ASSERT_EQ(test,
			rk_mpp_job_write_regs(job, image,
					      RK_MPP_RKVDEC_START_BASE,
					      &start_value, &start_seen), 0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0, RK_MPP_RKVDEC_REG_FMT),
			(u32)RK_MPP_RKVDEC_FMT_VP9D);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 0, 64), 0x80002000U);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 0, 160), 0x80000004U);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 0, 162), 0U);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 0, 164), 0x80001000U);
	/* 161 and 173 are address words of the other codecs only. */
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 0, 161), stale);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 0, 173), stale);

	/* RKVENC2: the handshake word takes the kernel's patched value. */
	job->client_type = RK_MPP_DEVICE_RKVENC;
	job->trans_count = 0;
	job->req_cnt = 1;
	job->reqs[0].req.offset = RK_MPP_RKVENC_START_BASE;
	hw->reg_size[0] = RK_MPP_RKVENC2_MIN_REG_SIZE;
	memset32(mmio, stale, mmio_words);
	memset(regs, 0, image_words * sizeof(u32));
	image->reg_words = RK_MPP_RKVENC_DCHS_WORD + 1;
	image->reg_bytes = image->reg_words * sizeof(u32);
	regs[RK_MPP_RKVENC_PIC_BASE_WORDS + 3] = 0x80003000;
	regs[RK_MPP_RKVENC_FMT_WORD] = RK_MPP_RKVENC_ENC_PIC_STND;
	regs[RK_MPP_RKVENC_DCHS_WORD] = RK_MPP_RKVENC_DCHS_RXE;
	rk_mpp_job_resources(job)->rkvenc_dchs_value = RK_MPP_RKVENC_DCHS_TXE;
	rk_mpp_job_resources(job)->rkvenc_dchs_override_valid = true;

	KUNIT_ASSERT_EQ(test,
			rk_mpp_job_write_regs(job, image,
					      RK_MPP_RKVENC_START_BASE,
					      &start_value, &start_seen), 0);
	KUNIT_EXPECT_TRUE(test, start_seen);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0, RK_MPP_RKVENC_FMT_WORD),
			(u32)RK_MPP_RKVENC_ENC_PIC_STND);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0, RK_MPP_RKVENC_DCHS_WORD),
			(u32)RK_MPP_RKVENC_DCHS_TXE);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0,
					     RK_MPP_RKVENC_PIC_BASE_WORDS + 3),
			0x80003000U);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0,
					     RK_MPP_RKVENC_PIC_BASE_WORDS + 23),
			0U);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0,
					     RK_MPP_RKVENC_PIC_BASE_WORDS + 24),
			stale);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0,
					     RK_MPP_RKVENC_OSD_BASE_WORDS + 20),
			0U);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0,
					     RK_MPP_RKVENC_OSD_BASE_WORDS + 19),
			stale);
	rk_mpp_job_resources(job)->rkvenc_dchs_override_valid = false;

	/* AV1: a block no span programs is left alone altogether. */
	job->client_type = RK_MPP_DEVICE_AV1DEC;
	job->reqs[0].req.offset = RK_MPP_AV1_IRQ_BASE;
	hw->reg_size[0] = RK_MPP_AV1_VCD_MIN_REG_SIZE;
	hw->regs[1] = (void __iomem *)cache_mmio;
	hw->reg_size[1] = RK_MPP_AV1_CACHE_MIN_REG_SIZE;
	memset32(mmio, stale, mmio_words);
	memset32(cache_mmio, stale, cache_words);
	memset(regs, 0, image_words * sizeof(u32));
	image->reg_words = image_words;
	image->reg_bytes = image->reg_words * sizeof(u32);
	regs[505] = 0x80004000;
	image->regions[1].regs = cache_image;
	image->regions[1].reg_words = cache_words;
	image->regions[1].reg_bytes = cache_words * sizeof(u32);
	cache_image[8] = 0x1;

	KUNIT_ASSERT_EQ(test,
			rk_mpp_job_write_regs(job, image, RK_MPP_AV1_IRQ_BASE,
					      &start_value, &start_seen), 0);
	KUNIT_EXPECT_TRUE(test, start_seen);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 0, 505), 0x80004000U);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 0, 507), 0U);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 0, 506), stale);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 1, 13), stale);
	/* A stale tile mode must not outlive the image's "no AFBC". */
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0, RK_MPP_AV1_PP_CONFIG_WORD),
			0U);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0, RK_MPP_AV1_DIMENSIONS_WORD),
			stale);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0, RK_MPP_AV1_PADDING_WORD),
			stale);

	/*
	 * Once the job programs the cache block, its addresses follow.  The
	 * image now selects AFBC too, so the words that size it follow.
	 */
	job->req_cnt = 2;
	job->reqs[1].req.offset = RK_MPP_AV1_CACHE_ABI_OFFSET +
				  RK_MPP_AV1_CACHE_STATUS0;
	job->reqs[1].req.size = sizeof(u32);
	regs[RK_MPP_AV1_PP_CONFIG_WORD] = RK_MPP_AV1_PP_TILE_16X16;
	regs[RK_MPP_AV1_DIMENSIONS_WORD] = (240U << 19) | (135U << 6);
	regs[RK_MPP_AV1_PADDING_WORD] = 8U << 20;

	KUNIT_ASSERT_EQ(test,
			rk_mpp_job_write_regs(job, image, RK_MPP_AV1_IRQ_BASE,
					      &start_value, &start_seen), 0);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 1, 8), 0x1U);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 1, 13), 0U);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 1, 147), 0U);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_hw_word(hw, 1, 14), stale);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0, RK_MPP_AV1_PP_CONFIG_WORD),
			(u32)RK_MPP_AV1_PP_TILE_16X16);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0, RK_MPP_AV1_DIMENSIONS_WORD),
			(240U << 19) | (135U << 6));
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0, RK_MPP_AV1_BIT_DEPTH_WORD),
			0U);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_hw_word(hw, 0, RK_MPP_AV1_PADDING_WORD),
			8U << 20);
}

static void rk_mpp_rkvdec2_link_irq_decode_kunit(struct kunit *test)
{
	u32 status = 0xdeadbeef;

	KUNIT_EXPECT_FALSE(test, rk_mpp_rkvdec2_link_irq_decode(0, 0x3ff,
								&status));
	KUNIT_EXPECT_EQ(test, status, 0xdeadbeefU);

	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_rkvdec2_link_irq_decode(RK_MPP_RKVDEC_LINK_IRQ_RAW,
							 0x155, &status));
	KUNIT_EXPECT_EQ(test, status, 0x155U);
	status = rk_mpp_rkvdec2_link_irq_ack(RK_MPP_RKVDEC_LINK_CORE_WORK_MODE |
		RK_MPP_RKVDEC_LINK_IRQ_RAW | GENMASK(11, 8) | 0x55);
	KUNIT_EXPECT_EQ(test, status,
			(u32)(RK_MPP_RKVDEC_LINK_CORE_WORK_MODE | 0x55));
}

static void rk_mpp_rkvdec2_fill_link_table_kunit(struct kunit *test)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_reg_image *image;
	struct rk_mpp_reg_result *result;
	u32 *regs;
	u32 *readback;
	u32 *table;
	struct rk_mpp_job *job;
	dma_addr_t iova = 0x12345000;
	dma_addr_t next = 0x12345400;
	u32 i;

	image = kunit_kzalloc(test, sizeof(*image), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, image);
	result = kunit_kzalloc(test, sizeof(*result), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, result);
	image->reg_words = 360;
	regs = kunit_kcalloc(test, image->reg_words, sizeof(*regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	readback = kunit_kcalloc(test, image->reg_words, sizeof(*readback),
				 GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, readback);
	table = kunit_kzalloc(test, rk_mpp_rkvdec2_link_node_size(info),
			      GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, table);
	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_mpp_activation_init(job);
	image->regs = regs;
	job->reg_builder.image = *image;
	job->reg_builder.state = RK_MPP_REG_BUILDER_SEALED;
	result->regions[0].regs = readback;
	result->regions[0].reg_words = image->reg_words;
	result->regions[0].reg_bytes = image->reg_words * sizeof(*readback);
	job->reg_result = *result;
	rk_mpp_job_resources(job)->rkvdec_link_vaddr = table;

	for (i = 0; i < image->reg_words; i++)
		regs[i] = 0xa5000000 | i;
	memset(table, 0xff, info->table_words * sizeof(*table));

	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvdec2_fill_link_table(image, info, table,
						       iova, next),
			0);

	KUNIT_EXPECT_EQ(test, table[info->next_word], lower_32_bits(next));
	KUNIT_EXPECT_EQ(test, table[info->readback_word],
			lower_32_bits(iova + 180 * sizeof(u32)));

	KUNIT_EXPECT_EQ(test, table[4], regs[8]);
	KUNIT_EXPECT_EQ(test, table[31], regs[35]);
	KUNIT_EXPECT_EQ(test, table[32], regs[64]);
	KUNIT_EXPECT_EQ(test, table[83], regs[115]);
	KUNIT_EXPECT_EQ(test, table[84], regs[128]);
	KUNIT_EXPECT_EQ(test, table[99], regs[143]);
	KUNIT_EXPECT_EQ(test, table[100], regs[160]);
	KUNIT_EXPECT_EQ(test, table[147], regs[207]);
	KUNIT_EXPECT_EQ(test, table[148], regs[224]);
	KUNIT_EXPECT_EQ(test, table[163], regs[239]);
	KUNIT_EXPECT_EQ(test, table[164], regs[256]);
	KUNIT_EXPECT_EQ(test, table[179], regs[271]);

	KUNIT_EXPECT_EQ(test, table[180], 0U);
	KUNIT_EXPECT_EQ(test, table[190], 0U);
	KUNIT_EXPECT_EQ(test, table[217], 0U);

	table[180] = 0x11111111;
	for (i = 0; i < 28; i++)
		table[190 + i] = 0xbb000000 | i;

	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvdec2_read_link_table(result, image, info, table,
						       0x1234),
			0);
	KUNIT_EXPECT_EQ(test, readback[RK_MPP_RKVDEC_LINK_STATUS_WORD],
			0x1234U);
	KUNIT_EXPECT_EQ(test, readback[258], 0xbb000000U);
	KUNIT_EXPECT_EQ(test, readback[285], 0xbb00001bU);
	KUNIT_EXPECT_EQ(test, regs[RK_MPP_RKVDEC_LINK_STATUS_WORD],
			0xa5000000U | RK_MPP_RKVDEC_LINK_STATUS_WORD);

	readback[RK_MPP_RKVDEC_LINK_STATUS_WORD] = 0;
	table[info->irq_status_word] = 0x2222;
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_read_ccu_link_table(job, info,
								 0x1234),
			0);
	KUNIT_EXPECT_EQ(test, readback[RK_MPP_RKVDEC_LINK_STATUS_WORD],
			0x2222U);
	KUNIT_EXPECT_FALSE(test, rk_mpp_rkvdec2_ccu_job_error(job, info));
	rk_mpp_job_resources(job)->rkvdec_ccu_started = true;
	readback[RK_MPP_RKVDEC_LINK_STATUS_WORD] = info->err_mask;
	KUNIT_EXPECT_TRUE(test, rk_mpp_rkvdec2_ccu_job_error(job, info));

	image->reg_words = 285;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvdec2_read_link_table(result, image, info, table,
						       0x1234),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvdec2_fill_link_table(image, info, table,
						       iova, next),
			-EINVAL);

	image->reg_words = 128;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvdec2_fill_link_table(image, info, table,
						       iova, next),
			-EINVAL);
}

static void rk_mpp_rkvdec2_link_table_ownership_kunit(struct kunit *test)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	unsigned long used[BITS_TO_LONGS(3)] = {};
	struct rk_mpp_reg_image *image;
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *job0;
	struct rk_mpp_job *job1;
	struct rk_mpp_job *job2;
	u32 *regs;
	u32 *table0;
	u32 *table1;
	u32 *table2;
	void *tables;
	u32 i;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	job0 = kunit_kzalloc(test, sizeof(*job0), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job0);
	job1 = kunit_kzalloc(test, sizeof(*job1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job1);
	job2 = kunit_kzalloc(test, sizeof(*job2), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job2);
	rk_mpp_activation_init(job0);
	rk_mpp_activation_init(job1);
	rk_mpp_activation_init(job2);
	image = kunit_kzalloc(test, sizeof(*image), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, image);
	image->reg_words = 360;

	hw->rkvdec_link_iova = 0x12345000;
	hw->rkvdec_link_capacity = 3;
	hw->rkvdec_link_used = used;
	hw->rkvdec_link_node_size = rk_mpp_rkvdec2_link_node_size(info);
	tables = kunit_kzalloc(test, 3 * hw->rkvdec_link_node_size, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tables);
	regs = kunit_kcalloc(test, image->reg_words, sizeof(*regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	hw->rkvdec_link_vaddr = tables;
	table0 = tables;
	table1 = (void *)((u8 *)tables + hw->rkvdec_link_node_size);
	table2 = (void *)((u8 *)tables + 2 * hw->rkvdec_link_node_size);
	image->regs = regs;
	job0->current_activation->selected_hw = hw;
	job0->reg_builder.image = *image;
	job1->current_activation->selected_hw = hw;
	job1->reg_builder.image = *image;
	job2->current_activation->selected_hw = hw;
	job2->reg_builder.image = *image;

	for (i = 0; i < image->reg_words; i++)
		regs[i] = 0xa5000000 | i;

	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_stage_link_table(job0), 0);
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_resources(job0)->rkvdec_link_active);
	KUNIT_EXPECT_EQ(test, rk_mpp_job_resources(job0)->rkvdec_link_index, 0U);
	KUNIT_EXPECT_TRUE(test, test_bit(0, used));
	KUNIT_EXPECT_EQ(test, table0[4], regs[8]);
	KUNIT_EXPECT_EQ(test, table0[info->next_word],
			(u32)(hw->rkvdec_link_iova + hw->rkvdec_link_node_size));

	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_stage_link_table(job1), 0);
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_resources(job1)->rkvdec_link_active);
	KUNIT_EXPECT_EQ(test, rk_mpp_job_resources(job1)->rkvdec_link_index, 1U);
	KUNIT_EXPECT_TRUE(test, test_bit(1, used));
	KUNIT_EXPECT_FALSE(test, test_bit(2, used));
	KUNIT_EXPECT_EQ(test, table0[info->next_word],
			(u32)rk_mpp_job_resources(job1)->rkvdec_link_iova);
	KUNIT_EXPECT_EQ(test, table1[info->next_word],
			(u32)(hw->rkvdec_link_iova +
			      2 * hw->rkvdec_link_node_size));

	rk_mpp_rkvdec2_release_link_table(job0);
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_resources(job0)->rkvdec_link_active);
	KUNIT_EXPECT_FALSE(test, test_bit(0, used));
	KUNIT_EXPECT_TRUE(test, test_bit(1, used));
	/*
	 * Release only returns the node.  The coordinator running list owns
	 * every chain rewrite, so a sibling table's next pointer must not
	 * change when another job's node is released or staged.
	 */
	KUNIT_EXPECT_EQ(test, table1[info->next_word],
			(u32)(hw->rkvdec_link_iova +
			      2 * hw->rkvdec_link_node_size));

	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_stage_link_table(job2), 0);
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_resources(job2)->rkvdec_link_active);
	KUNIT_EXPECT_EQ(test, rk_mpp_job_resources(job2)->rkvdec_link_index, 0U);
	KUNIT_EXPECT_TRUE(test, test_bit(0, used));
	KUNIT_EXPECT_EQ(test, table1[info->next_word],
			(u32)(hw->rkvdec_link_iova +
			      2 * hw->rkvdec_link_node_size));
	/*
	 * The third job reuses node 0.  Node 2 is the spare that reservation
	 * always keeps: every staged table prelinks to it and none owns it.
	 */
	KUNIT_EXPECT_EQ(test, table0[info->next_word],
			(u32)(hw->rkvdec_link_iova +
			      2 * hw->rkvdec_link_node_size));
	KUNIT_EXPECT_FALSE(test, test_bit(2, used));
	KUNIT_EXPECT_EQ(test, table2[info->next_word], 0U);

	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_stage_link_table(job0), -ENOSPC);
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_resources(job0)->rkvdec_link_active);

	rk_mpp_rkvdec2_release_link_table(job1);
	rk_mpp_rkvdec2_release_link_table(job2);
	KUNIT_EXPECT_FALSE(test, test_bit(0, used));
	KUNIT_EXPECT_FALSE(test, test_bit(1, used));
	KUNIT_EXPECT_FALSE(test, test_bit(2, used));
}

static void rk_mpp_rkvdec2_link_table_ccu_ref_kunit(struct kunit *test)
{
	struct rk_mpp_hw *ccu;
	struct rk_mpp_job *job;

	ccu = rk_mpp_kunit_alloc_hw(test, true);
	KUNIT_ASSERT_NOT_NULL(test, ccu);
	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_mpp_activation_init(job);

	refcount_set(&ccu->refs, 1);
	rk_mpp_job_resources(job)->rkvdec_ccu = ccu;

	rk_mpp_rkvdec2_release_link_table(job);

	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_job_resources(job)->rkvdec_ccu, NULL);
	KUNIT_EXPECT_TRUE(test, completion_done(&ccu->released));
}

static void rk_mpp_rkvdec2_ccu_running_list_kunit(struct kunit *test)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_cluster *cluster;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_hw *core;
	struct rk_mpp_job *job0;
	struct rk_mpp_job *job1;
	struct rk_mpp_job *done;
	u32 *table0;
	u32 *table1;

	cluster = kunit_kzalloc(test, sizeof(*cluster), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cluster);
	ccu = rk_mpp_kunit_alloc_hw(test, true);
	KUNIT_ASSERT_NOT_NULL(test, ccu);
	core = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, core);
	job0 = kunit_kzalloc(test, sizeof(*job0), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job0);
	job1 = kunit_kzalloc(test, sizeof(*job1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job1);
	rk_mpp_activation_init(job0);
	rk_mpp_activation_init(job1);
	table0 = kunit_kcalloc(test, info->table_words, sizeof(*table0),
			       GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, table0);
	table1 = kunit_kcalloc(test, info->table_words, sizeof(*table1),
			       GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, table1);

	cluster->coordinator = ccu;
	ccu->cluster = cluster;
	core->cluster = cluster;
	INIT_LIST_HEAD(&job0->rkvdec_ccu_node);
	INIT_LIST_HEAD(&job1->rkvdec_ccu_node);
	refcount_set(&job0->refs, 1);
	refcount_set(&job1->refs, 1);
	rk_mpp_job_resources(job0)->rkvdec_ccu = ccu;
	job0->current_activation->selected_hw = core;
	rk_mpp_job_resources(job0)->rkvdec_link_vaddr = table0;
	rk_mpp_job_resources(job0)->rkvdec_link_iova = 0x1000;
	rk_mpp_job_resources(job1)->rkvdec_ccu = ccu;
	job1->current_activation->selected_hw = core;
	rk_mpp_job_resources(job1)->rkvdec_link_vaddr = table1;
	rk_mpp_job_resources(job1)->rkvdec_link_iova = 0x2000;

	core->cluster = NULL;
	KUNIT_EXPECT_EQ(test, rk_mpp_cluster_add_ccu_job(cluster, job0),
			-EXDEV);
	KUNIT_EXPECT_TRUE(test, list_empty(&ccu->rkvdec_ccu_jobs));
	core->cluster = cluster;
	KUNIT_EXPECT_EQ(test, rk_mpp_cluster_add_ccu_job(cluster, job0), 0);
	KUNIT_EXPECT_EQ(test, table0[info->next_word], 0U);
	KUNIT_EXPECT_EQ(test, rk_mpp_cluster_add_ccu_job(cluster, job1), 0);
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_resources(job0)->rkvdec_ccu_listed);
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_resources(job1)->rkvdec_ccu_listed);
	KUNIT_EXPECT_EQ(test, table0[info->next_word], 0x2000U);
	KUNIT_EXPECT_EQ(test, table1[info->next_word], 0U);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_cluster_first_done_job(cluster, ccu),
			    NULL);

	table1[info->irq_status_word] = 0x1234;
	done = rk_mpp_cluster_first_done_job(cluster, ccu);
	KUNIT_EXPECT_PTR_EQ(test, done, job1);
	KUNIT_EXPECT_EQ(test, refcount_read(&job1->refs), 2);
	refcount_dec(&job1->refs);
	KUNIT_EXPECT_EQ(test, refcount_read(&job1->refs), 1);

	table0[info->irq_status_word] = 0x5678;
	done = rk_mpp_cluster_first_done_job(cluster, ccu);
	KUNIT_EXPECT_PTR_EQ(test, done, job0);
	KUNIT_EXPECT_EQ(test, refcount_read(&job0->refs), 2);
	refcount_dec(&job0->refs);

	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_cluster_remove_ccu_job(cluster, job1, ccu));
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_resources(job1)->rkvdec_ccu_listed);
	KUNIT_EXPECT_EQ(test, table0[info->next_word], 0U);
	done = rk_mpp_cluster_first_done_job(cluster, ccu);
	KUNIT_EXPECT_PTR_EQ(test, done, job0);
	refcount_dec(&job0->refs);

	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_cluster_remove_ccu_job(cluster, job0, ccu));
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_resources(job0)->rkvdec_ccu_listed);
	KUNIT_EXPECT_TRUE(test, list_empty(&ccu->rkvdec_ccu_jobs));
}

static void rk_mpp_rkvdec2_ccu_job_done_kunit(struct kunit *test)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_job *job;
	u32 *table;

	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	table = kunit_kcalloc(test, info->table_words, sizeof(*table),
			      GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, table);

	KUNIT_EXPECT_FALSE(test, rk_mpp_rkvdec2_ccu_job_done(NULL, info));
	rk_mpp_activation_init(job);
	KUNIT_EXPECT_FALSE(test, rk_mpp_rkvdec2_ccu_job_done(job, info));

	rk_mpp_job_resources(job)->rkvdec_link_vaddr = table;
	KUNIT_EXPECT_FALSE(test, rk_mpp_rkvdec2_ccu_job_done(job, info));
	table[info->irq_status_word] = 0x40;
	KUNIT_EXPECT_TRUE(test, rk_mpp_rkvdec2_ccu_job_done(job, info));
}

static struct rk_mpp_cluster_power_lease *
rk_mpp_cluster_power_lease_kunit(struct kunit *test,
				 struct rk_mpp_cluster *cluster,
				 struct rk_mpp_hw **cores, u32 count)
{
	struct rk_mpp_cluster_power_lease *lease;
	u32 i;

	lease = kunit_kzalloc(test, struct_size(lease, power_lease_cores, count),
			      GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, lease);
	refcount_set(&lease->power_lease_refs, 1);
	lease->power_lease_cluster = cluster;
	lease->power_lease_core_count = count;
	for (i = 0; i < count; i++)
		lease->power_lease_cores[i] = cores[i];

	return lease;
}

static void rk_mpp_rkvdec2_ccu_power_transfer_kunit(struct kunit *test)
{
	struct rk_mpp_cluster_power_lease *lease0;
	struct rk_mpp_cluster_power_lease *lease1;
	struct rk_mpp_cluster *cluster;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_hw *core0;
	struct rk_mpp_hw *core1;
	struct rk_mpp_hw *core2;
	struct rk_mpp_hw *cores[2];
	struct rk_mpp_job *from;
	struct rk_mpp_job *to;
	bool acquired_now = true;

	cluster = kunit_kzalloc(test, sizeof(*cluster), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cluster);
	ccu = rk_mpp_kunit_alloc_hw(test, true);
	KUNIT_ASSERT_NOT_NULL(test, ccu);
	core0 = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, core0);
	core1 = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, core1);
	core2 = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, core2);
	from = kunit_kzalloc(test, sizeof(*from), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, from);
	to = kunit_kzalloc(test, sizeof(*to), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, to);
	rk_mpp_activation_init(from);
	rk_mpp_activation_init(to);
	refcount_set(&core0->refs, 2);
	refcount_set(&core1->refs, 3);
	refcount_set(&core2->refs, 4);
	atomic_set(&core0->power_count, 1);
	atomic_set(&core1->power_count, 2);
	atomic_set(&core2->power_count, 3);

	rk_mpp_job_resources(from)->rkvdec_ccu_powered = true;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvdec2_acquire_ccu_power(from, NULL,
							 &acquired_now),
			0);
	KUNIT_EXPECT_FALSE(test, acquired_now);
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_resources(from)->rkvdec_ccu_powered);
	rk_mpp_rkvdec2_release_ccu_power(from, NULL);
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_resources(from)->rkvdec_ccu_powered);
	rk_mpp_rkvdec2_release_ccu_power(from, NULL);
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_resources(from)->rkvdec_ccu_powered);

	cluster->coordinator = ccu;
	ccu->cluster = cluster;
	INIT_LIST_HEAD(&to->rkvdec_ccu_node);
	list_add_tail(&to->rkvdec_ccu_node, &ccu->rkvdec_ccu_jobs);
	cores[0] = core0;
	cores[1] = core1;
	lease0 = rk_mpp_cluster_power_lease_kunit(test, cluster, cores,
						  ARRAY_SIZE(cores));
	rk_mpp_job_resources(from)->rkvdec_ccu_power_lease = lease0;

	rk_mpp_cluster_transfer_power_lease(cluster, from, ccu);

	KUNIT_EXPECT_EQ(test, rk_mpp_cluster_power_lease_core_count(from), 0U);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_job_resources(from)->rkvdec_ccu_power_lease, NULL);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_job_resources(to)->rkvdec_ccu_power_lease, lease0);
	KUNIT_EXPECT_PTR_EQ(test, lease0->power_lease_cluster, cluster);
	KUNIT_EXPECT_EQ(test, refcount_read(&lease0->power_lease_refs), 1U);
	KUNIT_EXPECT_EQ(test, rk_mpp_cluster_power_lease_core_count(to), 2U);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_cluster_power_lease_core(to, 0), core0);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_cluster_power_lease_core(to, 1), core1);
	KUNIT_EXPECT_EQ(test, refcount_read(&core0->refs), 2U);
	KUNIT_EXPECT_EQ(test, refcount_read(&core1->refs), 3U);
	KUNIT_EXPECT_EQ(test, atomic_read(&core0->power_count), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&core1->power_count), 2);

	cores[0] = core2;
	lease1 = rk_mpp_cluster_power_lease_kunit(test, cluster, cores, 1);
	rk_mpp_job_resources(from)->rkvdec_ccu_power_lease = lease1;
	rk_mpp_cluster_transfer_power_lease(cluster, from, ccu);

	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_job_resources(from)->rkvdec_ccu_power_lease, lease1);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_job_resources(to)->rkvdec_ccu_power_lease, lease0);
	KUNIT_EXPECT_EQ(test, rk_mpp_cluster_power_lease_core_count(from), 1U);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_cluster_power_lease_core(from, 0), core2);
	KUNIT_EXPECT_EQ(test, rk_mpp_cluster_power_lease_core_count(to), 2U);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_cluster_power_lease_core(to, 0), core0);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_cluster_power_lease_core(to, 1), core1);
	KUNIT_EXPECT_EQ(test, refcount_read(&core2->refs), 4U);
	KUNIT_EXPECT_EQ(test, atomic_read(&core2->power_count), 3);
}

static void rk_mpp_rkvdec2_release_power_transfer_kunit(struct kunit *test)
{
	struct rk_mpp_cluster_power_lease *lease;
	struct rk_mpp_cluster *cluster;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_hw *core0;
	struct rk_mpp_hw *core1;
	struct rk_mpp_hw *cores[2];
	struct rk_mpp_job *from;
	struct rk_mpp_job *to;

	cluster = kunit_kzalloc(test, sizeof(*cluster), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cluster);
	ccu = rk_mpp_kunit_alloc_hw(test, true);
	KUNIT_ASSERT_NOT_NULL(test, ccu);
	core0 = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, core0);
	core1 = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, core1);
	from = kunit_kzalloc(test, sizeof(*from), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, from);
	to = kunit_kzalloc(test, sizeof(*to), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, to);
	rk_mpp_activation_init(from);
	rk_mpp_activation_init(to);

	cluster->coordinator = ccu;
	ccu->cluster = cluster;
	core0->cluster = cluster;
	core1->cluster = cluster;
	refcount_set(&ccu->refs, 1);
	INIT_LIST_HEAD(&from->rkvdec_ccu_node);
	INIT_LIST_HEAD(&to->rkvdec_ccu_node);
	list_add_tail(&from->rkvdec_ccu_node, &ccu->rkvdec_ccu_jobs);
	list_add_tail(&to->rkvdec_ccu_node, &ccu->rkvdec_ccu_jobs);
	from->current_activation->selected_hw = core0;
	to->current_activation->selected_hw = core1;
	rk_mpp_job_resources(from)->rkvdec_ccu = ccu;
	rk_mpp_job_resources(from)->rkvdec_ccu_started = true;
	rk_mpp_job_resources(from)->rkvdec_ccu_listed = true;
	cores[0] = core0;
	cores[1] = core1;
	lease = rk_mpp_cluster_power_lease_kunit(test, cluster, cores,
						 ARRAY_SIZE(cores));
	rk_mpp_job_resources(from)->rkvdec_ccu_power_lease = lease;

	rk_mpp_rkvdec2_release_link_table(from);

	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_job_resources(from)->rkvdec_ccu, NULL);
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_resources(from)->rkvdec_ccu_started);
	KUNIT_EXPECT_EQ(test, rk_mpp_cluster_power_lease_core_count(from), 0U);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_job_resources(from)->rkvdec_ccu_power_lease, NULL);
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_resources(from)->rkvdec_ccu_listed);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_job_resources(to)->rkvdec_ccu_power_lease, lease);
	KUNIT_EXPECT_EQ(test, refcount_read(&lease->power_lease_refs), 1U);
	KUNIT_EXPECT_EQ(test, rk_mpp_cluster_power_lease_core_count(to), 2U);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_cluster_power_lease_core(to, 0),
			    from->current_activation->selected_hw);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_cluster_power_lease_core(to, 1), core1);
	KUNIT_EXPECT_TRUE(test, completion_done(&ccu->released));
}

static void rk_mpp_rkvdec2_ccu_relink_unfinished_kunit(struct kunit *test)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_cluster *cluster;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_job *job0;
	struct rk_mpp_job *job1;
	struct rk_mpp_job *job2;
	u32 *table0;
	u32 *table1;
	u32 *table2;
	unsigned long flags;

	cluster = kunit_kzalloc(test, sizeof(*cluster), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cluster);
	ccu = rk_mpp_kunit_alloc_hw(test, true);
	KUNIT_ASSERT_NOT_NULL(test, ccu);
	job0 = kunit_kzalloc(test, sizeof(*job0), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job0);
	job1 = kunit_kzalloc(test, sizeof(*job1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job1);
	job2 = kunit_kzalloc(test, sizeof(*job2), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job2);
	rk_mpp_activation_init(job0);
	rk_mpp_activation_init(job1);
	rk_mpp_activation_init(job2);
	table0 = kunit_kcalloc(test, info->table_words, sizeof(*table0),
			       GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, table0);
	table1 = kunit_kcalloc(test, info->table_words, sizeof(*table1),
			       GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, table1);
	table2 = kunit_kcalloc(test, info->table_words, sizeof(*table2),
			       GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, table2);

	cluster->coordinator = ccu;
	ccu->cluster = cluster;
	INIT_LIST_HEAD(&job0->rkvdec_ccu_node);
	INIT_LIST_HEAD(&job1->rkvdec_ccu_node);
	INIT_LIST_HEAD(&job2->rkvdec_ccu_node);
	rk_mpp_job_resources(job0)->rkvdec_link_vaddr = table0;
	rk_mpp_job_resources(job0)->rkvdec_link_iova = 0x1000;
	rk_mpp_job_resources(job1)->rkvdec_link_vaddr = table1;
	rk_mpp_job_resources(job1)->rkvdec_link_iova = 0x2000;
	rk_mpp_job_resources(job2)->rkvdec_link_vaddr = table2;
	rk_mpp_job_resources(job2)->rkvdec_link_iova = 0x3000;

	list_add_tail(&job0->rkvdec_ccu_node, &ccu->rkvdec_ccu_jobs);
	list_add_tail(&job1->rkvdec_ccu_node, &ccu->rkvdec_ccu_jobs);
	list_add_tail(&job2->rkvdec_ccu_node, &ccu->rkvdec_ccu_jobs);
	rk_mpp_job_resources(job0)->rkvdec_ccu_listed = true;
	rk_mpp_job_resources(job1)->rkvdec_ccu_listed = true;
	rk_mpp_job_resources(job2)->rkvdec_ccu_listed = true;
	table0[info->next_word] = 0x2000;
	table1[info->next_word] = 0x3000;
	table2[info->next_word] = 0x4000;
	table1[info->irq_status_word] = 0x80;

	spin_lock_irqsave(&ccu->lock, flags);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_cluster_relink_unfinished_locked(cluster, ccu),
			2U);
	spin_unlock_irqrestore(&ccu->lock, flags);

	KUNIT_EXPECT_EQ(test, table0[info->next_word], 0x3000U);
	KUNIT_EXPECT_EQ(test, table1[info->next_word], 0x3000U);
	KUNIT_EXPECT_EQ(test, table2[info->next_word], 0U);
}

static void rk_mpp_rkvdec2_ccu_collect_unfinished_kunit(struct kunit *test)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_cluster *cluster;
	struct rk_mpp_job **jobs = NULL;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_job *job0;
	struct rk_mpp_job *job1;
	struct rk_mpp_job *job2;
	u32 *table0;
	u32 *table1;
	u32 *table2;
	u32 count = 0;

	cluster = kunit_kzalloc(test, sizeof(*cluster), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cluster);
	ccu = rk_mpp_kunit_alloc_hw(test, true);
	KUNIT_ASSERT_NOT_NULL(test, ccu);
	job0 = kunit_kzalloc(test, sizeof(*job0), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job0);
	job1 = kunit_kzalloc(test, sizeof(*job1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job1);
	job2 = kunit_kzalloc(test, sizeof(*job2), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job2);
	rk_mpp_activation_init(job0);
	rk_mpp_activation_init(job1);
	rk_mpp_activation_init(job2);
	table0 = kunit_kcalloc(test, info->table_words, sizeof(*table0),
			       GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, table0);
	table1 = kunit_kcalloc(test, info->table_words, sizeof(*table1),
			       GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, table1);
	table2 = kunit_kcalloc(test, info->table_words, sizeof(*table2),
			       GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, table2);

	cluster->coordinator = ccu;
	ccu->cluster = cluster;
	INIT_LIST_HEAD(&job0->rkvdec_ccu_node);
	INIT_LIST_HEAD(&job1->rkvdec_ccu_node);
	INIT_LIST_HEAD(&job2->rkvdec_ccu_node);
	refcount_set(&job0->refs, 1);
	refcount_set(&job1->refs, 1);
	refcount_set(&job2->refs, 1);
	rk_mpp_job_resources(job0)->rkvdec_link_vaddr = table0;
	rk_mpp_job_resources(job1)->rkvdec_link_vaddr = table1;
	rk_mpp_job_resources(job2)->rkvdec_link_vaddr = table2;
	table1[info->irq_status_word] = 0x40;

	list_add_tail(&job0->rkvdec_ccu_node, &ccu->rkvdec_ccu_jobs);
	list_add_tail(&job1->rkvdec_ccu_node, &ccu->rkvdec_ccu_jobs);
	list_add_tail(&job2->rkvdec_ccu_node, &ccu->rkvdec_ccu_jobs);

	KUNIT_EXPECT_EQ(test,
			rk_mpp_cluster_collect_unfinished_jobs(cluster, ccu,
							       &jobs, &count),
			0);
	KUNIT_ASSERT_EQ(test, count, 2U);
	KUNIT_ASSERT_NOT_NULL(test, jobs);
	KUNIT_EXPECT_PTR_EQ(test, jobs[0], job0);
	KUNIT_EXPECT_PTR_EQ(test, jobs[1], job2);
	KUNIT_EXPECT_EQ(test, refcount_read(&job0->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&job1->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&job2->refs), 2);

	rk_mpp_job_put(job0);
	rk_mpp_job_put(job2);
	kfree(jobs);
}

static void rk_mpp_rkvdec2_ccu_descriptor_kunit(struct kunit *test)
{
	struct rk_mpp_hw *ccu;
	struct rk_mpp_job *job;
	u32 *ccu_regs;

	ccu = rk_mpp_kunit_alloc_hw(test, true);
	KUNIT_ASSERT_NOT_NULL(test, ccu);
	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_mpp_activation_init(job);
	ccu_regs = kunit_kcalloc(test,
				 (RK_MPP_RKVDEC_CCU_CFG_DONE_BASE +
				  sizeof(*ccu_regs)) / sizeof(*ccu_regs),
				 sizeof(*ccu_regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_regs);

	rk_mpp_job_resources(job)->rkvdec_ccu = ccu;
	rk_mpp_job_resources(job)->rkvdec_link_iova = 0x12345000;
	rk_mpp_job_resources(job)->rkvdec_link_active = true;

	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_fill_ccu_descriptor(job,
								 0x30000), 0);
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_resources(job)->rkvdec_ccu_desc_valid);
	KUNIT_EXPECT_EQ(test, rk_mpp_job_resources(job)->rkvdec_ccu_core_work, 0x30000U);
	KUNIT_EXPECT_EQ(test, rk_mpp_job_resources(job)->rkvdec_ccu_cfg_addr, 0x12345000U);
	KUNIT_EXPECT_EQ(test, rk_mpp_job_resources(job)->rkvdec_ccu_link_mode,
			(u32)RK_MPP_RKVDEC_LINK_ADD_CFG_NUM);
	KUNIT_EXPECT_EQ(test, rk_mpp_job_resources(job)->rkvdec_ccu_ctrl,
			(u32)RK_MPP_RKVDEC_CCU_AUTOGATE);
	KUNIT_EXPECT_EQ(test, rk_mpp_job_resources(job)->rkvdec_ccu_work,
			(u32)RK_MPP_RKVDEC_CCU_WORK_EN);
	KUNIT_EXPECT_EQ(test, rk_mpp_job_resources(job)->rkvdec_ccu_cfg_done,
			(u32)RK_MPP_RKVDEC_CCU_CFG_DONE);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_ccu_link_mode(job, false),
			(u32)RK_MPP_RKVDEC_LINK_ADD_CFG_NUM);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_ccu_link_mode(job, true),
			(u32)(RK_MPP_RKVDEC_CCU_ADD_MODE |
			      RK_MPP_RKVDEC_LINK_ADD_CFG_NUM));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(rk_mpp_job_resources(job)->rkvdec_ccu_started));
	rk_mpp_rkvdec2_write_ccu_doorbell(job, (void __iomem *)ccu_regs);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(rk_mpp_job_resources(job)->rkvdec_ccu_started));
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_CFG_DONE_BASE /
				 sizeof(*ccu_regs)],
			(u32)RK_MPP_RKVDEC_CCU_CFG_DONE);

	rk_mpp_job_resources(job)->rkvdec_ccu_desc_valid = false;
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_fill_ccu_descriptor(job, 0),
			-EINVAL);
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_resources(job)->rkvdec_ccu_desc_valid);
}

static void rk_mpp_rkvdec2_ccu_descriptor_core_mask_kunit(struct kunit *test)
{
	struct rk_mpp_session *session;
	struct device_node *ccu_node;
	struct rk_mpp_service *srv;
	struct rk_mpp_hw *core0;
	struct rk_mpp_hw *core1;
	struct device *ccu_dev;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_job *job;

	ccu_node = kunit_kzalloc(test, sizeof(*ccu_node), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_node);
	ccu_dev = kunit_kzalloc(test, sizeof(*ccu_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_dev);
	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	session = kunit_kzalloc(test, sizeof(*session), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	ccu = rk_mpp_kunit_alloc_hw(test, true);
	KUNIT_ASSERT_NOT_NULL(test, ccu);
	core0 = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, core0);
	core1 = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, core1);
	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_mpp_activation_init(job);

	ccu_dev->of_node = ccu_node;
	mutex_init(&srv->hw_lock);
	INIT_LIST_HEAD(&srv->hw_list);
	session->srv = srv;
	ccu->dev = ccu_dev;
	ccu->regs[0] = (void __iomem *)0x1;
	ccu->reg_size[0] = RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE + sizeof(u32);
	core0->ccu_node = ccu_node;
	core0->core_mask = 0x00010001;
	core0->online = true;
	core1->ccu_node = ccu_node;
	core1->core_mask = 0x00020002;
	core1->online = true;
	INIT_LIST_HEAD(&ccu->link);
	INIT_LIST_HEAD(&core0->link);
	INIT_LIST_HEAD(&core1->link);
	list_add_tail(&core0->link, &srv->hw_list);
	list_add_tail(&core1->link, &srv->hw_list);

	job->session = session;
	job->current_activation->selected_hw = core0;
	rk_mpp_job_resources(job)->rkvdec_ccu = ccu;
	rk_mpp_job_resources(job)->rkvdec_link_iova = 0x12345000;
	rk_mpp_job_resources(job)->rkvdec_link_active = true;

	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_prepare_ccu_descriptor(job), 0);
	KUNIT_EXPECT_EQ(test, rk_mpp_job_resources(job)->rkvdec_ccu_core_work, 0x00030003U);

	core1->online = false;
	rk_mpp_job_resources(job)->rkvdec_ccu_desc_valid = false;
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_prepare_ccu_descriptor(job), 0);
	KUNIT_EXPECT_EQ(test, rk_mpp_job_resources(job)->rkvdec_ccu_core_work, 0x00010001U);

	core1->online = true;
	core1->rkvdec_ccu_mode = RK_MPP_RKVDEC_CCU_MODE_HARD;
	core1->iommu_domain = kunit_kzalloc(test, 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, core1->iommu_domain);
	core0->rkvdec_ccu_mode = RK_MPP_RKVDEC_CCU_MODE_HARD;
	rk_mpp_job_resources(job)->rkvdec_ccu_desc_valid = false;
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_prepare_ccu_descriptor(job),
			-EXDEV);
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_resources(job)->rkvdec_ccu_desc_valid);
}

static void rk_mpp_rkvdec2_ccu_stop_command_kunit(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_stop_command(0x00010001),
			0x00010001U);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_stop_command(0x00020002),
			0x00020002U);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_stop_command(0x00030003),
			0x00030003U);
	/* High write-enable bits alone must never request a vacuous stop. */
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_stop_command(0x00030000), 0U);
}

static void rk_mpp_rkvdec2_fixed_rcb_link_kunit(struct kunit *test)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_hw *hw;
	u32 *regs;
	u32 *link;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	hw->rcb_iova = 0x80000000;
	hw->rcb_size = 0x400;
	hw->rcb_count = 2;
	regs = kunit_kcalloc(test, 160, sizeof(*regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	link = kunit_kcalloc(test, 0x60 / sizeof(*link), sizeof(*link),
			     GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, link);

	hw->regs[0] = (void __iomem *)regs;
	hw->reg_size[0] = 160 * sizeof(*regs);
	hw->regs[RK_MPP_RKVDEC_LINK_REGION] = (void __iomem *)link;
	hw->reg_size[RK_MPP_RKVDEC_LINK_REGION] = 0x60;
	hw->rcb_descs[0].index = 10;
	hw->rcb_descs[0].size = 0x100;
	hw->rcb_descs[1].index = 12;
	hw->rcb_descs[1].size = 0x80;

	rk_mpp_rkvdec2_prepare_core_for_ccu(hw);
	KUNIT_EXPECT_EQ(test, regs[10], 0x80000000U);
	KUNIT_EXPECT_EQ(test, regs[12], 0x80000100U);
	KUNIT_EXPECT_EQ(test,
			link[info->irq_base / sizeof(*link)] &
			RK_MPP_RKVDEC_LINK_FIX_RCB,
			(u32)RK_MPP_RKVDEC_LINK_FIX_RCB);
	KUNIT_EXPECT_EQ(test,
			link[info->irq_base / sizeof(*link)] &
			RK_MPP_RKVDEC_LINK_CCU_WORK_MODE,
			(u32)RK_MPP_RKVDEC_LINK_CCU_WORK_MODE);

	regs[10] = 0;
	rk_mpp_rkvdec2_prepare_core_for_ccu(hw);
	KUNIT_EXPECT_EQ(test, regs[10], 0U);

	link[info->irq_base / sizeof(*link)] = 0;
	hw->rcb_size = 0x100;
	rk_mpp_rkvdec2_prepare_core_for_ccu(hw);
	KUNIT_EXPECT_EQ(test,
			link[info->irq_base / sizeof(*link)] &
			RK_MPP_RKVDEC_LINK_FIX_RCB, 0U);
}

static void rk_mpp_rkvdec2_cache_config_kunit(struct kunit *test)
{
	struct rk_mpp_hw *hw;
	u32 *regs;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	regs = kunit_kcalloc(test,
			     RK_MPP_RKVDEC2_MIN_REG_SIZE / sizeof(*regs),
			     sizeof(*regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);

	hw->regs[0] = (void __iomem *)regs;
	hw->reg_size[0] = RK_MPP_RKVDEC2_MIN_REG_SIZE - sizeof(u32);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_configure_cache(hw), -ENODEV);
	KUNIT_EXPECT_EQ(test,
			regs[RK_MPP_RKVDEC_CACHE0_SIZE_BASE / sizeof(*regs)],
			0U);

	hw->reg_size[0] = RK_MPP_RKVDEC2_MIN_REG_SIZE;
	/* The success path issues MMIO; simulate powered clocks for the assert. */
	atomic_set(&hw->power_count, 1);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_configure_cache(hw), 0);
	KUNIT_EXPECT_EQ(test,
			regs[RK_MPP_RKVDEC_CACHE0_SIZE_BASE / sizeof(*regs)],
			(u32)RK_MPP_RKVDEC_CACHE_CFG);
	KUNIT_EXPECT_EQ(test,
			regs[RK_MPP_RKVDEC_CACHE1_SIZE_BASE / sizeof(*regs)],
			(u32)RK_MPP_RKVDEC_CACHE_CFG);
	KUNIT_EXPECT_EQ(test,
			regs[RK_MPP_RKVDEC_CACHE2_SIZE_BASE / sizeof(*regs)],
			(u32)RK_MPP_RKVDEC_CACHE_CFG);
	KUNIT_EXPECT_EQ(test,
			regs[RK_MPP_RKVDEC_CLR_CACHE0_BASE / sizeof(*regs)], 1U);
	KUNIT_EXPECT_EQ(test,
			regs[RK_MPP_RKVDEC_CLR_CACHE1_BASE / sizeof(*regs)], 1U);
	KUNIT_EXPECT_EQ(test,
			regs[RK_MPP_RKVDEC_CLR_CACHE2_BASE / sizeof(*regs)], 1U);
	KUNIT_EXPECT_EQ(test,
			regs[RK_MPP_RKVDEC_MAX_READS_BASE / sizeof(*regs)],
			(u32)RK_MPP_RKVDEC_MAX_READS);
}

static bool
rk_mpp_kunit_finish_observed(struct rk_mpp_hw *hw, struct rk_mpp_hw *ccu,
			     struct rk_mpp_activation_claim_token *token,
			     enum rk_mpp_activation_terminal_observation observation,
			     u32 hw_status, bool bus_idle_checked,
			     int bus_idle_status)
{
	return rk_mpp_activation_finish_observed_terminal(hw, ccu, token,
							  observation, hw_status,
							  bus_idle_checked,
							  bus_idle_status);
}

static void rk_mpp_hw_take_active_if_kunit(struct kunit *test)
{
	static const enum rk_mpp_activation_transition_reason blocked[] = {
		RK_MPP_TRANSITION_IRQ,
		RK_MPP_TRANSITION_CCU_DONE,
		RK_MPP_TRANSITION_TIMEOUT,
	};
	static const enum rk_mpp_activation_transition_reason allowed[] = {
		RK_MPP_TRANSITION_START_FAILURE,
		RK_MPP_TRANSITION_IOMMU_FAULT,
		RK_MPP_TRANSITION_SESSION_RESET,
		RK_MPP_TRANSITION_SESSION_CLOSE,
		RK_MPP_TRANSITION_REMOVE,
		RK_MPP_TRANSITION_SHUTDOWN,
		RK_MPP_TRANSITION_CCU_DEPENDENT_ABORT,
	};
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *job0;
	struct rk_mpp_job *job1;
	struct rk_mpp_activation *active;
	struct rk_mpp_activation *claimed;
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_activation_claim_token other_claim = {};
	unsigned long flags;
	bool collision_restored;
	bool finished;
	bool restored;
	u64 refused_generation;
	u64 refused_sequence;
	u64 generation;
	u32 irq_status = 0;
	u32 i;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	job0 = kunit_kzalloc(test, sizeof(*job0), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job0);
	job1 = kunit_kzalloc(test, sizeof(*job1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job1);

	refcount_set(&job0->refs, 1);
	refcount_set(&job1->refs, 1);
	rk_mpp_activation_init(job0);
	rk_mpp_activation_init(job1);
	active = job0->current_activation;
	job0->current_activation->selected_hw = hw;
	job1->current_activation->selected_hw = hw;
	job0->current_activation->watchdog_deadline = 123;
	job0->current_activation->watchdog_deadline_valid = true;
	hw->activation_generation_seq = U64_MAX;
	/*
	 * Only a pristine activation installs.  One that still carries a
	 * watchdog deadline is refused before it consumes a generation.
	 */
	spin_lock_irqsave(&hw->lock, flags);
	generation = rk_mpp_hw_install_active_locked(hw, job0);
	spin_unlock_irqrestore(&hw->lock, flags);
	KUNIT_EXPECT_EQ(test, generation, 0ULL);
	KUNIT_EXPECT_EQ(test, hw->activation_generation_seq, U64_MAX);
	KUNIT_EXPECT_TRUE(test, rk_mpp_activation_ref_empty(&hw->active_ref));
	KUNIT_EXPECT_EQ(test, job0->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_UNINSTALLED);
	job0->current_activation->watchdog_deadline = 0;
	job0->current_activation->watchdog_deadline_valid = false;
	spin_lock_irqsave(&hw->lock, flags);
	generation = rk_mpp_hw_install_active_locked(hw, job0);
	spin_unlock_irqrestore(&hw->lock, flags);
	KUNIT_EXPECT_EQ(test, generation, 1ULL);
	KUNIT_EXPECT_EQ(test, hw->activation_generation_seq, 1ULL);
	KUNIT_EXPECT_PTR_EQ(test, job0->current_activation->job, job0);
	KUNIT_EXPECT_EQ(test, job0->current_activation->generation, 1ULL);
	KUNIT_EXPECT_EQ(test, job0->current_activation->watchdog_deadline, 0UL);
	KUNIT_EXPECT_FALSE(test, job0->current_activation->watchdog_deadline_valid);
	KUNIT_EXPECT_EQ(test, job0->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SLOTTED);
	KUNIT_EXPECT_EQ(test, job0->current_activation->transition_reason,
			(enum rk_mpp_activation_transition_reason)
			RK_MPP_TRANSITION_NONE);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_storage_released(job0->current_activation));
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_storage_released(job1->current_activation));
	hw->irq_status = 0x1234;

	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_take_active_if(hw, job1,
							  &irq_status, &claim));
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.activation, job0->current_activation);
	KUNIT_EXPECT_EQ(test, irq_status, 0U);
	KUNIT_EXPECT_EQ(test, hw->irq_status, 0x1234U);
	KUNIT_EXPECT_EQ(test, job0->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SLOTTED);
	KUNIT_EXPECT_EQ(test, job0->current_activation->transition_reason,
			(enum rk_mpp_activation_transition_reason)
			RK_MPP_TRANSITION_NONE);
	spin_lock_irqsave(&hw->lock, flags);
	claimed = rk_mpp_hw_claim_active_locked(hw, active, generation,
						RK_MPP_TRANSITION_NONE, &claim);
	spin_unlock_irqrestore(&hw->lock, flags);
	KUNIT_EXPECT_PTR_EQ(test, claimed, NULL);
	spin_lock_irqsave(&hw->lock, flags);
	claimed = rk_mpp_hw_claim_active_locked(hw, active, generation,
						RK_MPP_TRANSITION_COUNT, &claim);
	spin_unlock_irqrestore(&hw->lock, flags);
	KUNIT_EXPECT_PTR_EQ(test, claimed, NULL);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.activation, active);
	KUNIT_EXPECT_EQ(test, job0->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SLOTTED);
	KUNIT_EXPECT_EQ(test, job0->current_activation->transition_reason,
			(enum rk_mpp_activation_transition_reason)
			RK_MPP_TRANSITION_NONE);

	hw->iommu_fault_pending = true;
	for (i = 0; i < ARRAY_SIZE(blocked); i++) {
		spin_lock_irqsave(&hw->lock, flags);
		claimed = rk_mpp_hw_claim_active_locked(hw, active, generation,
							blocked[i], &claim);
		spin_unlock_irqrestore(&hw->lock, flags);
		KUNIT_EXPECT_PTR_EQ(test, claimed, NULL);
		KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.activation,
				    job0->current_activation);
		KUNIT_EXPECT_EQ(test, job0->current_activation->slot_state,
				(enum rk_mpp_activation_slot_state)
				RK_MPP_ACTIVATION_SLOTTED);
		KUNIT_EXPECT_EQ(test, job0->current_activation->transition_reason,
				(enum rk_mpp_activation_transition_reason)
				RK_MPP_TRANSITION_NONE);
	}
	for (i = 0; i < ARRAY_SIZE(allowed); i++) {
		spin_lock_irqsave(&hw->lock, flags);
		claimed = rk_mpp_hw_claim_active_locked(hw, active, generation,
							allowed[i], &claim);
		spin_unlock_irqrestore(&hw->lock, flags);
		KUNIT_ASSERT_PTR_EQ(test, claimed, job0->current_activation);
		KUNIT_EXPECT_EQ(test, job0->current_activation->slot_state,
				(enum rk_mpp_activation_slot_state)
				RK_MPP_ACTIVATION_CLAIMED);
		KUNIT_EXPECT_EQ(test, job0->current_activation->transition_reason,
				(enum rk_mpp_activation_transition_reason)allowed[i]);
		spin_lock_irqsave(&hw->lock, flags);
		restored = rk_mpp_hw_restore_active_locked(hw, &claim);
		spin_unlock_irqrestore(&hw->lock, flags);
		KUNIT_ASSERT_TRUE(test, restored);
	}
	hw->iommu_fault_pending = false;

	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_take_active_if(hw, job0,
							 &irq_status, &claim));
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.activation, NULL);
	KUNIT_EXPECT_EQ(test, irq_status, 0x1234U);
	KUNIT_EXPECT_EQ(test, hw->irq_status, 0U);
	KUNIT_EXPECT_EQ(test, job0->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_CLAIMED);
	KUNIT_EXPECT_EQ(test, job0->current_activation->transition_reason,
			(enum rk_mpp_activation_transition_reason)
			RK_MPP_TRANSITION_CCU_DONE);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_storage_released(job0->current_activation));

	spin_lock_irqsave(&hw->lock, flags);
	refused_generation = rk_mpp_hw_install_active_locked(hw, job0);
	refused_sequence = hw->activation_generation_seq;
	rk_mpp_hw_install_active_locked(hw, job1);
	collision_restored =
		rk_mpp_hw_restore_active_locked(hw, &claim);
	claimed = rk_mpp_hw_claim_active_locked(hw, job1->current_activation, 0,
						RK_MPP_TRANSITION_START_FAILURE,
						&other_claim);
	spin_unlock_irqrestore(&hw->lock, flags);
	KUNIT_EXPECT_EQ(test, refused_generation, 0ULL);
	KUNIT_EXPECT_EQ(test, refused_sequence, 1ULL);
	KUNIT_EXPECT_FALSE(test, collision_restored);
	KUNIT_EXPECT_PTR_EQ(test, claimed, job1->current_activation);
	KUNIT_EXPECT_EQ(test, job0->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_CLAIMED);
	KUNIT_EXPECT_EQ(test, job0->current_activation->transition_reason,
			(enum rk_mpp_activation_transition_reason)
			RK_MPP_TRANSITION_CCU_DONE);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_storage_released(job1->current_activation));
	mutex_lock(&hw->run_lock);
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &other_claim,
					     RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED,
					     0, false, 0);
	KUNIT_ASSERT_TRUE(test, finished);
	mutex_unlock(&hw->run_lock);
	KUNIT_EXPECT_TRUE(test, rk_mpp_activation_claim_put(&other_claim));
	KUNIT_EXPECT_EQ(test, refcount_read(&job1->refs), 1);

	spin_lock_irqsave(&hw->lock, flags);
	restored = rk_mpp_hw_restore_active_locked(hw, &claim);
	spin_unlock_irqrestore(&hw->lock, flags);
	KUNIT_ASSERT_TRUE(test, restored);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.activation, job0->current_activation);
	KUNIT_EXPECT_EQ(test, job0->current_activation->generation, 1ULL);
	KUNIT_EXPECT_EQ(test, job0->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SLOTTED);
	KUNIT_EXPECT_EQ(test, job0->current_activation->transition_reason,
			(enum rk_mpp_activation_transition_reason)
			RK_MPP_TRANSITION_NONE);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_storage_released(job0->current_activation));
	spin_lock_irqsave(&hw->lock, flags);
	claimed = rk_mpp_hw_claim_active_locked(hw, job0->current_activation, 0,
						RK_MPP_TRANSITION_START_FAILURE,
						&claim);
	spin_unlock_irqrestore(&hw->lock, flags);
	KUNIT_ASSERT_PTR_EQ(test, claimed, job0->current_activation);
	mutex_lock(&hw->run_lock);
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &claim,
					     RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED,
					     0, false, 0);
	KUNIT_ASSERT_TRUE(test, finished);
	mutex_unlock(&hw->run_lock);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_claim_put(&claim));
	KUNIT_EXPECT_EQ(test, refcount_read(&job0->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&job0->current_activation->refs), 1);
}

static void rk_mpp_activation_recovered_terminal_kunit(struct kunit *test)
{
	struct rk_mpp_activation_ref quarantine_ref = {};
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_activation_claim_token cleanup_claim = {};
	struct rk_mpp_activation_claim_token group_claim = {};
	struct rk_mpp_activation_claim_token quarantine_claim = {};
	struct rk_mpp_cluster_recovery_result core = {
		.reset_effect = RK_MPP_RESET_TERMINALLY_ISOLATED,
		.quiesced = true,
	};
	struct rk_mpp_cluster_recovery_result group = {
		.reset_effect = RK_MPP_RESET_TERMINALLY_ISOLATED,
		.quiesced = true,
	};
	struct rk_mpp_cluster_recovery_result bad_group = {};
	struct rk_mpp_cluster_recovery_result unproved = {};
	struct rk_mpp_cluster *cluster;
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_hw *hw;
	struct device *ccu_dev;
	struct device *hw_dev;
	struct rk_mpp_job *job;
	struct rk_mpp_job *group_job;
	struct rk_mpp_job *quarantined_job;
	struct rk_mpp_job *occupant;
	struct rk_mpp_job *claimed_job;
	struct rk_mpp_activation *quarantined_activation;
	unsigned long flags;
	bool finished;
	bool quarantine_linked;
	bool storage_released;
	bool restored;
	int ret;
	u64 generation;
	u64 quarantine_generation;
	struct rk_mpp_hw *peer;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	session = kunit_kzalloc(test, sizeof(*session), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	peer = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, peer);
	peer->srv = srv;
	ccu = rk_mpp_kunit_alloc_hw(test, true);
	KUNIT_ASSERT_NOT_NULL(test, ccu);
	ccu_dev = kunit_kzalloc(test, sizeof(*ccu_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_dev);
	hw_dev = kunit_kzalloc(test, sizeof(*hw_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hw_dev);
	cluster = kunit_kzalloc(test, sizeof(*cluster), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cluster);
	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	group_job = kunit_kzalloc(test, sizeof(*group_job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, group_job);
	quarantined_job = kunit_kzalloc(test, sizeof(*quarantined_job),
					GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, quarantined_job);
	occupant = kunit_kzalloc(test, sizeof(*occupant), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, occupant);

	device_initialize(hw_dev);
	hw_dev->init_name = "kunit-phase3h-core";
	hw_dev->release = rk_mpp_kunit_device_release;
	ret = kunit_add_action_or_reset(test, rk_mpp_kunit_put_device, hw_dev);
	KUNIT_ASSERT_EQ(test, ret, 0);
	device_initialize(ccu_dev);
	ccu_dev->init_name = "kunit-phase3h-ccu";
	ccu_dev->release = rk_mpp_kunit_device_release;
	ret = kunit_add_action_or_reset(test, rk_mpp_kunit_put_device, ccu_dev);
	KUNIT_ASSERT_EQ(test, ret, 0);
	rk_mpp_service_state_init(srv);
	session->srv = srv;
	mutex_init(&session->lock);
	hw->srv = srv;
	hw->match = &rk_mpp_rkvdec2_core;
	hw->dev = hw_dev;
	hw->online = true;
	ccu->srv = srv;
	ccu->match = &rk_mpp_rkvdec2_ccu;
	ccu->dev = ccu_dev;
	ccu->online = true;
	cluster->coordinator = ccu;
	cluster->member_type = RK_MPP_DEVICE_RKVDEC;
	WRITE_ONCE(hw->cluster, cluster);
	WRITE_ONCE(ccu->cluster, cluster);

	job->session = session;
	refcount_set(&job->refs, 1);
	rk_mpp_activation_init(job);
	job->current_activation->selected_hw = hw;
	spin_lock_irqsave(&hw->lock, flags);
	generation = rk_mpp_hw_install_active_locked(hw, job);
	spin_unlock_irqrestore(&hw->lock, flags);
	KUNIT_ASSERT_NE(test, generation, 0ULL);
	/* Every HARD-CCU owner takes recovery before a core run lock. */
	mutex_lock(&ccu->ccu_recovery_lock);
	mutex_lock(&hw->run_lock);
	claimed_job = rk_mpp_hw_take_active_job(hw, RK_MPP_TRANSITION_TIMEOUT,
						NULL, &claim);
	KUNIT_ASSERT_PTR_EQ(test, claimed_job, job);
	KUNIT_EXPECT_PTR_EQ(test, claim.ref.activation, job->current_activation);
	KUNIT_EXPECT_EQ(test, claim.ref.generation, generation);
	KUNIT_EXPECT_TRUE(test, rk_mpp_activation_ref_valid(&claim.ref));
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 2);
	finished = rk_mpp_activation_finish_terminal(hw, NULL, &claim, 0,
						     &core, 0, NULL);
	KUNIT_ASSERT_TRUE(test, finished);
	KUNIT_EXPECT_EQ(test, job->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_RETIRED);
	KUNIT_EXPECT_EQ(test, job->current_activation->closure.terminal_scope,
			(enum rk_mpp_activation_retirement_scope)
			RK_MPP_ACTIVATION_RETIREMENT_CORE);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_claim_put(&claim));
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);

	group_job->session = session;
	refcount_set(&group_job->refs, 1);
	rk_mpp_activation_init(group_job);
	rk_mpp_job_resources(group_job)->rkvdec_ccu = ccu;
	group_job->current_activation->selected_hw = hw;
	spin_lock_irqsave(&hw->lock, flags);
	generation = rk_mpp_hw_install_active_locked(hw, group_job);
	spin_unlock_irqrestore(&hw->lock, flags);
	KUNIT_ASSERT_NE(test, generation, 0ULL);
	claimed_job = rk_mpp_hw_take_active_job(hw, RK_MPP_TRANSITION_REMOVE,
						NULL, &group_claim);
	KUNIT_ASSERT_PTR_EQ(test, claimed_job, group_job);
	finished = rk_mpp_activation_finish_terminal(hw, ccu, &group_claim, 0,
						     &core, 0, &bad_group);
	KUNIT_EXPECT_FALSE(test, finished);
	KUNIT_EXPECT_EQ(test, group_job->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_CLAIMED);
	finished = rk_mpp_activation_finish_terminal(hw, ccu, &group_claim,
						     -EIO, &unproved, 0,
						     &group);
	KUNIT_ASSERT_TRUE(test, finished);
	KUNIT_EXPECT_EQ(test, group_job->current_activation->closure.terminal_scope,
			(enum rk_mpp_activation_retirement_scope)
			RK_MPP_ACTIVATION_RETIREMENT_CCU_GROUP);
	KUNIT_EXPECT_TRUE(test,
			  group_job->current_activation->closure.group.valid);
	KUNIT_EXPECT_TRUE(test,
			  group_job->current_activation->closure.core.valid);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_claim_put(&group_claim));
	KUNIT_EXPECT_EQ(test, refcount_read(&group_job->refs), 1);

	quarantined_job->session = session;
	refcount_set(&quarantined_job->refs, 1);
	rk_mpp_activation_init(quarantined_job);
	rk_mpp_job_resources(quarantined_job)->rkvdec_ccu = ccu;
	quarantined_job->current_activation->selected_hw = hw;
	spin_lock_irqsave(&hw->lock, flags);
	generation = rk_mpp_hw_install_active_locked(hw, quarantined_job);
	spin_unlock_irqrestore(&hw->lock, flags);
	KUNIT_ASSERT_NE(test, generation, 0ULL);
	quarantined_activation = quarantined_job->current_activation;
	mutex_lock(&srv->sched_lock);
	session->rkvdec_dispatch_owner = quarantined_activation;
	mutex_unlock(&srv->sched_lock);
	claimed_job = rk_mpp_hw_take_active_job(hw, RK_MPP_TRANSITION_SHUTDOWN,
						NULL, &quarantine_claim);
	KUNIT_ASSERT_PTR_EQ(test, claimed_job, quarantined_job);
	quarantine_generation = quarantine_claim.ref.generation;
	occupant->session = session;
	refcount_set(&occupant->refs, 1);
	rk_mpp_activation_init(occupant);
	occupant->current_activation->selected_hw = hw;
	spin_lock_irqsave(&hw->lock, flags);
	generation = rk_mpp_hw_install_active_locked(hw, occupant);
	spin_unlock_irqrestore(&hw->lock, flags);
	KUNIT_ASSERT_NE(test, generation, 0ULL);
	finished = rk_mpp_activation_finish_terminal(hw, NULL, &quarantine_claim,
						     0, &core, 0, NULL);
	KUNIT_EXPECT_FALSE(test, finished);
	quarantined_activation->generation++;
	quarantined_activation->slot_state = RK_MPP_ACTIVATION_UNINSTALLED;
	quarantined_activation->transition_reason = RK_MPP_TRANSITION_NONE;
	restored = rk_mpp_hw_restore_or_quarantine(hw, ccu, &quarantine_claim,
						   false, -EUCLEAN, -EIO, &unproved,
						   0, &bad_group);
	KUNIT_EXPECT_FALSE(test, restored);
	KUNIT_EXPECT_PTR_EQ(test, quarantine_claim.ref.activation, NULL);
	KUNIT_EXPECT_EQ(test, quarantined_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_QUARANTINED);
	quarantine_linked =
		!list_empty(&quarantined_activation->quarantine_link);
	KUNIT_EXPECT_TRUE(test, quarantine_linked);
	KUNIT_EXPECT_EQ(test, quarantined_activation->closure.terminal_scope,
			(enum rk_mpp_activation_retirement_scope)
			RK_MPP_ACTIVATION_RETIREMENT_CCU_GROUP);
	KUNIT_EXPECT_TRUE(test, quarantined_activation->closure.group.valid);
	KUNIT_EXPECT_EQ(test, quarantined_activation->closure.group.status, 0);
	KUNIT_EXPECT_TRUE(test, quarantined_activation->closure.core.valid);
	KUNIT_EXPECT_EQ(test, quarantined_activation->closure.core.status, -EIO);
	storage_released =
		rk_mpp_activation_storage_released(quarantined_activation);
	KUNIT_EXPECT_FALSE(test, storage_released);
	KUNIT_EXPECT_PTR_EQ(test, session->rkvdec_dispatch_owner,
			    quarantined_activation);
	KUNIT_EXPECT_TRUE(test, hw->recovery_failed);
	KUNIT_EXPECT_TRUE(test, ccu->recovery_failed);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_usable(hw));
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_job_is_quarantined(hw,
							     quarantined_job));
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_has_quarantined_activation(hw));
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_has_quarantined_activation(ccu));
	/* Only a device that shares something with the core is held back. */
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_has_quarantined_activation(peer));
	peer->dma_group = (struct rk_mpp_dma_group *)&peer->dma_group_link;
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_has_quarantined_activation(peer));
	hw->dma_group = peer->dma_group;
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_has_quarantined_activation(peer));
	hw->dma_group = NULL;
	WRITE_ONCE(peer->cluster, cluster);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_has_quarantined_activation(peer));
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->quarantine_count), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&quarantined_job->refs), 2);
	claimed_job = rk_mpp_hw_take_active_job(hw,
						RK_MPP_TRANSITION_START_FAILURE,
						NULL, &cleanup_claim);
	KUNIT_EXPECT_PTR_EQ(test, claimed_job, occupant);
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &cleanup_claim,
					     RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED,
					     0, false, 0);
	KUNIT_ASSERT_TRUE(test, finished);
	mutex_unlock(&hw->run_lock);
	mutex_unlock(&ccu->ccu_recovery_lock);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_claim_put(&cleanup_claim));
	KUNIT_EXPECT_EQ(test, refcount_read(&occupant->refs), 1);

	mutex_lock(&srv->quarantine_lock);
	quarantine_ref.activation = quarantined_activation;
	quarantine_ref.generation = quarantine_generation;
	list_del_init(&quarantined_activation->quarantine_link);
	atomic_dec(&srv->quarantine_count);
	mutex_unlock(&srv->quarantine_lock);
	quarantined_activation->generation = quarantine_ref.generation;
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_ref_put(&quarantine_ref));
	KUNIT_EXPECT_EQ(test, refcount_read(&quarantined_job->refs), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->quarantine_count), 0);
}

static void rk_mpp_activation_observed_terminal_kunit(struct kunit *test)
{
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_activation_claim_token ccu_claim = {};
	struct rk_mpp_activation_claim_token decoder_claim = {};
	struct rk_mpp_activation_claim_token irq_claim = {};
	struct rk_mpp_cluster *cluster;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *ccu_job;
	struct rk_mpp_job *decoder_job;
	struct rk_mpp_job *irq_job;
	struct rk_mpp_job *start_job;
	struct rk_mpp_job *claimed_job;
	unsigned long flags;
	bool finished;
	u64 generation;

	start_job = kunit_kzalloc(test, sizeof(*start_job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, start_job);
	irq_job = kunit_kzalloc(test, sizeof(*irq_job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, irq_job);
	decoder_job = kunit_kzalloc(test, sizeof(*decoder_job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, decoder_job);
	ccu_job = kunit_kzalloc(test, sizeof(*ccu_job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_job);
	cluster = kunit_kzalloc(test, sizeof(*cluster), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cluster);
	ccu = rk_mpp_kunit_alloc_hw(test, true);
	KUNIT_ASSERT_NOT_NULL(test, ccu);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);

	cluster->coordinator = ccu;
	WRITE_ONCE(hw->cluster, cluster);
	WRITE_ONCE(ccu->cluster, cluster);
	/* Every HARD-CCU owner takes recovery before a core run lock. */
	mutex_lock(&ccu->ccu_recovery_lock);
	mutex_lock(&hw->run_lock);

	refcount_set(&start_job->refs, 1);
	start_job->client_type = RK_MPP_DEVICE_RKVENC;
	rk_mpp_activation_init(start_job);
	start_job->current_activation->selected_hw = hw;
	spin_lock_irqsave(&hw->lock, flags);
	generation = rk_mpp_hw_install_active_locked(hw, start_job);
	spin_unlock_irqrestore(&hw->lock, flags);
	KUNIT_ASSERT_NE(test, generation, 0ULL);
	claimed_job =
		rk_mpp_hw_take_active_job(hw, RK_MPP_TRANSITION_START_FAILURE,
					  NULL, &claim);
	KUNIT_ASSERT_PTR_EQ(test, claimed_job, start_job);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_storage_released(start_job->current_activation));
	KUNIT_EXPECT_FALSE(test, rk_mpp_activation_claim_put(&claim));
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &claim,
					     RK_MPP_ACTIVATION_OBSERVATION_NONE, 0, false, 0);
	KUNIT_EXPECT_FALSE(test, finished);
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &claim,
					     RK_MPP_ACTIVATION_OBSERVATION_COUNT, 0, false, 0);
	KUNIT_EXPECT_FALSE(test, finished);
	KUNIT_EXPECT_EQ(test, start_job->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_CLAIMED);
	KUNIT_EXPECT_FALSE(test,
			   start_job->current_activation->closure.observation.valid);
	claim.ref.generation++;
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &claim,
					     RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED,
					     0, false, 0);
	KUNIT_EXPECT_FALSE(test, finished);
	claim.ref.generation--;
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &claim,
					     RK_MPP_ACTIVATION_OBSERVATION_IRQ_ACCEPTED,
					     1, false, 0);
	KUNIT_EXPECT_FALSE(test, finished);
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &claim,
					     RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED,
					     0, false, 0);
	KUNIT_ASSERT_TRUE(test, finished);
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &claim,
					     RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED,
					     0, false, 0);
	KUNIT_EXPECT_FALSE(test, finished);
	KUNIT_EXPECT_EQ(test, start_job->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_RETIRED);
	KUNIT_EXPECT_EQ(test,
			start_job->current_activation->closure.observation.kind,
			(enum rk_mpp_activation_terminal_observation)
			RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED);
	KUNIT_EXPECT_TRUE(test,
			  start_job->current_activation->closure.observation.valid);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_storage_released(start_job->current_activation));
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_claim_put(&claim));
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_storage_released(start_job->current_activation));
	KUNIT_EXPECT_EQ(test, refcount_read(&start_job->refs), 1);

	refcount_set(&irq_job->refs, 1);
	irq_job->client_type = RK_MPP_DEVICE_RKVENC;
	rk_mpp_activation_init(irq_job);
	irq_job->current_activation->selected_hw = hw;
	spin_lock_irqsave(&hw->lock, flags);
	generation = rk_mpp_hw_install_active_locked(hw, irq_job);
	spin_unlock_irqrestore(&hw->lock, flags);
	KUNIT_ASSERT_NE(test, generation, 0ULL);
	claimed_job = rk_mpp_hw_take_active_job(hw, RK_MPP_TRANSITION_IRQ,
						NULL, &irq_claim);
	KUNIT_ASSERT_PTR_EQ(test, claimed_job, irq_job);
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &irq_claim,
					     RK_MPP_ACTIVATION_OBSERVATION_IRQ_ACCEPTED,
					     0, false, 0);
	KUNIT_EXPECT_FALSE(test, finished);
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &irq_claim,
					     RK_MPP_ACTIVATION_OBSERVATION_IRQ_ACCEPTED,
			0x40, false, 0);
	KUNIT_ASSERT_TRUE(test, finished);
	KUNIT_EXPECT_EQ(test,
			irq_job->current_activation->closure.observation.hw_status,
			0x40U);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_claim_put(&irq_claim));
	KUNIT_EXPECT_EQ(test, refcount_read(&irq_job->refs), 1);

	refcount_set(&decoder_job->refs, 1);
	decoder_job->client_type = RK_MPP_DEVICE_RKVDEC;
	rk_mpp_activation_init(decoder_job);
	decoder_job->current_activation->selected_hw = hw;
	spin_lock_irqsave(&hw->lock, flags);
	generation = rk_mpp_hw_install_active_locked(hw, decoder_job);
	spin_unlock_irqrestore(&hw->lock, flags);
	KUNIT_ASSERT_NE(test, generation, 0ULL);
	claimed_job = rk_mpp_hw_take_active_job(hw, RK_MPP_TRANSITION_IRQ,
						NULL, &decoder_claim);
	KUNIT_ASSERT_PTR_EQ(test, claimed_job, decoder_job);
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &decoder_claim,
					     RK_MPP_ACTIVATION_OBSERVATION_IRQ_ACCEPTED,
					     1, false, 0);
	KUNIT_EXPECT_FALSE(test, finished);
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &decoder_claim,
					     RK_MPP_ACTIVATION_OBSERVATION_IRQ_ACCEPTED,
			1, true, -ETIMEDOUT);
	KUNIT_ASSERT_TRUE(test, finished);
	KUNIT_EXPECT_TRUE(test,
			  decoder_job->current_activation->closure.observation
				  .bus_idle_checked);
	KUNIT_EXPECT_EQ(test,
			decoder_job->current_activation->closure.observation
				.bus_idle_status,
			-ETIMEDOUT);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_claim_put(&decoder_claim));
	KUNIT_EXPECT_EQ(test, refcount_read(&decoder_job->refs), 1);

	refcount_set(&ccu_job->refs, 1);
	ccu_job->client_type = RK_MPP_DEVICE_RKVDEC;
	rk_mpp_activation_init(ccu_job);
	rk_mpp_job_resources(ccu_job)->rkvdec_ccu = ccu;
	ccu_job->current_activation->selected_hw = hw;
	spin_lock_irqsave(&hw->lock, flags);
	generation = rk_mpp_hw_install_active_locked(hw, ccu_job);
	spin_unlock_irqrestore(&hw->lock, flags);
	KUNIT_ASSERT_NE(test, generation, 0ULL);
	claimed_job =
		rk_mpp_hw_take_active_job(hw, RK_MPP_TRANSITION_CCU_DONE,
					  NULL, &ccu_claim);
	KUNIT_ASSERT_PTR_EQ(test, claimed_job, ccu_job);
	finished =
		rk_mpp_kunit_finish_observed(hw, ccu, &ccu_claim,
					     RK_MPP_ACTIVATION_OBSERVATION_CCU_DONE_ACCEPTED,
			0x80, false, -EOPNOTSUPP);
	KUNIT_ASSERT_TRUE(test, finished);
	KUNIT_EXPECT_EQ(test,
			ccu_job->current_activation->closure.observation
				.bus_idle_status,
			-EOPNOTSUPP);
	KUNIT_EXPECT_FALSE(test,
			   ccu_job->current_activation->closure.terminal.valid);
	KUNIT_EXPECT_FALSE(test,
			   ccu_job->current_activation->closure.group.valid);
	ccu_job->current_activation->closure.terminal.valid = true;
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_storage_released(ccu_job->current_activation));
	ccu_job->current_activation->closure.terminal.valid = false;
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_storage_released(ccu_job->current_activation));
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_claim_put(&ccu_claim));
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_storage_released(ccu_job->current_activation));
	KUNIT_EXPECT_EQ(test, refcount_read(&ccu_job->refs), 1);
	mutex_unlock(&hw->run_lock);
	mutex_unlock(&ccu->ccu_recovery_lock);
}

static void rk_mpp_activation_ref_ownership_kunit(struct kunit *test)
{
	struct rk_mpp_activation_ref active = {};
	struct rk_mpp_activation_ref timeout = {};
	struct rk_mpp_activation_ref moved = {};
	struct rk_mpp_activation_ref refused = {};
	struct rk_mpp_job *job;
	struct rk_mpp_activation *activation;

	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	refcount_set(&job->refs, 1);
	rk_mpp_activation_init(job);
	activation = job->current_activation;
	activation->generation = 17;

	KUNIT_EXPECT_TRUE(test, rk_mpp_activation_ref_empty(&active));
	KUNIT_EXPECT_TRUE(test, rk_mpp_activation_refs_released(activation));
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&active, activation));
	KUNIT_EXPECT_EQ(test, refcount_read(&activation->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 2);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_ref_get(&active, activation));

	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_clone(&timeout, &active));
	KUNIT_EXPECT_EQ(test, refcount_read(&activation->refs), 3);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 3);
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_clone(&refused, &active));
	KUNIT_EXPECT_EQ(test, refcount_read(&activation->refs), 4);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 4);
	refused.generation++;
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_ref_clone(&moved, &refused));
	KUNIT_EXPECT_TRUE(test, rk_mpp_activation_ref_empty(&moved));
	refused.generation--;

	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_ref_move(&moved, &active));
	KUNIT_EXPECT_TRUE(test, rk_mpp_activation_ref_empty(&active));
	KUNIT_EXPECT_EQ(test, refcount_read(&activation->refs), 4);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 4);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_activation_ref_move(&timeout, &moved));

	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_ref_put(&timeout));
	KUNIT_EXPECT_EQ(test, refcount_read(&activation->refs), 3);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 3);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_ref_put(&refused));
	KUNIT_EXPECT_EQ(test, refcount_read(&activation->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 2);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_ref_put(&moved));
	KUNIT_EXPECT_TRUE(test, rk_mpp_activation_ref_empty(&moved));
	KUNIT_EXPECT_EQ(test, refcount_read(&activation->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
	KUNIT_EXPECT_TRUE(test, rk_mpp_activation_refs_released(activation));
}

static void rk_mpp_activation_reason_arbitration_kunit(struct kunit *test)
{
	static const enum rk_mpp_activation_transition_reason reasons[] = {
		RK_MPP_TRANSITION_START_FAILURE,
		RK_MPP_TRANSITION_IRQ,
		RK_MPP_TRANSITION_CCU_DONE,
		RK_MPP_TRANSITION_TIMEOUT,
		RK_MPP_TRANSITION_IOMMU_FAULT,
		RK_MPP_TRANSITION_SESSION_RESET,
		RK_MPP_TRANSITION_SESSION_CLOSE,
		RK_MPP_TRANSITION_REMOVE,
		RK_MPP_TRANSITION_SHUTDOWN,
		RK_MPP_TRANSITION_CCU_DEPENDENT_ABORT,
	};
	static const int results[] = {
		-ENODEV, -EIO, -EIO, -ETIMEDOUT, -EIO,
		-ECANCELED, -ECANCELED, -ENODEV, -ESHUTDOWN, -EIO,
	};
	struct rk_mpp_activation activation;
	bool noted;
	int forward;
	int reverse;
	u32 i;
	u32 j;

	BUILD_BUG_ON(ARRAY_SIZE(reasons) != ARRAY_SIZE(results));
	for (i = 0; i < ARRAY_SIZE(reasons); i++) {
		for (j = 0; j < ARRAY_SIZE(reasons); j++) {
			enum rk_mpp_activation_transition_reason a = reasons[i];
			enum rk_mpp_activation_transition_reason b = reasons[j];
			int result_a = results[i];
			int result_b = results[j];

			rk_mpp_activation_storage_init(&activation, NULL);
			noted = rk_mpp_activation_note_reason(&activation, a, true,
							      result_a);
			KUNIT_ASSERT_TRUE(test, noted);
			noted = rk_mpp_activation_note_reason(&activation, b, true,
							      result_b);
			KUNIT_ASSERT_TRUE(test, noted);
			noted = rk_mpp_activation_arbitrate(&activation, &forward);
			KUNIT_ASSERT_TRUE(test, noted);

			rk_mpp_activation_storage_init(&activation, NULL);
			noted = rk_mpp_activation_note_reason(&activation, b, true,
							      result_b);
			KUNIT_ASSERT_TRUE(test, noted);
			noted = rk_mpp_activation_note_reason(&activation, a, true,
							      result_a);
			KUNIT_ASSERT_TRUE(test, noted);
			noted = rk_mpp_activation_arbitrate(&activation, &reverse);
			KUNIT_ASSERT_TRUE(test, noted);
			KUNIT_EXPECT_EQ(test, forward, reverse);
		}
	}

	rk_mpp_activation_storage_init(&activation, NULL);
	noted = rk_mpp_activation_note_reason(&activation,
					      RK_MPP_TRANSITION_IRQ, true, 0);
	KUNIT_ASSERT_TRUE(test, noted);
	noted = rk_mpp_activation_note_reason(&activation,
					      RK_MPP_TRANSITION_SESSION_CLOSE,
					      true, -ECANCELED);
	KUNIT_ASSERT_TRUE(test, noted);
	noted = rk_mpp_activation_arbitrate(&activation, &forward);
	KUNIT_ASSERT_TRUE(test, noted);
	KUNIT_EXPECT_EQ(test, forward, -ECANCELED);

	rk_mpp_activation_storage_init(&activation, NULL);
	noted = rk_mpp_activation_note_reason(&activation,
					      RK_MPP_TRANSITION_IRQ, true, 0);
	KUNIT_ASSERT_TRUE(test, noted);
	noted = rk_mpp_activation_note_reason(&activation,
					      RK_MPP_TRANSITION_IRQ, true, -EIO);
	KUNIT_ASSERT_TRUE(test, noted);
	noted = rk_mpp_activation_arbitrate(&activation, &forward);
	KUNIT_ASSERT_TRUE(test, noted);
	KUNIT_EXPECT_EQ(test, forward, -EIO);
	rk_mpp_activation_storage_init(&activation, NULL);
	noted = rk_mpp_activation_note_reason(&activation,
					      RK_MPP_TRANSITION_IRQ, true, -EIO);
	KUNIT_ASSERT_TRUE(test, noted);
	noted = rk_mpp_activation_note_reason(&activation,
					      RK_MPP_TRANSITION_IRQ, true, 0);
	KUNIT_ASSERT_TRUE(test, noted);
	noted = rk_mpp_activation_arbitrate(&activation, &reverse);
	KUNIT_ASSERT_TRUE(test, noted);
	KUNIT_EXPECT_EQ(test, reverse, -EIO);
}

static void
rk_mpp_activation_selected_hw_release_kunit(struct kunit *test)
{
	struct rk_mpp_session session = {};
	struct rk_mpp_hw *uninstalled_hw;
	struct rk_mpp_hw *terminal_hw;
	struct rk_mpp_job *uninstalled_job;
	struct rk_mpp_job *terminal_job;
	struct rk_mpp_activation *uninstalled;
	struct rk_mpp_activation *terminal;
	bool released;

	mutex_init(&session.lock);
	uninstalled_hw = kunit_kzalloc(test, sizeof(*uninstalled_hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, uninstalled_hw);
	terminal_hw = kunit_kzalloc(test, sizeof(*terminal_hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, terminal_hw);
	refcount_set(&uninstalled_hw->refs, 1);
	refcount_set(&terminal_hw->refs, 1);
	init_completion(&uninstalled_hw->released);
	init_completion(&terminal_hw->released);

	uninstalled_job = kunit_kzalloc(test, sizeof(*uninstalled_job),
					GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, uninstalled_job);
	uninstalled_job->session = &session;
	rk_mpp_activation_init(uninstalled_job);
	uninstalled = uninstalled_job->current_activation;
	uninstalled->selected_hw = uninstalled_hw;
	released = rk_mpp_activation_release_selected_hw(uninstalled);
	KUNIT_ASSERT_TRUE(test, released);
	KUNIT_EXPECT_PTR_EQ(test,
			    uninstalled->selected_hw,
			    NULL);
	KUNIT_EXPECT_TRUE(test, completion_done(&uninstalled_hw->released));
	/* A second exact cleanup is a count-neutral completion/abort race. */
	released = rk_mpp_activation_release_selected_hw(uninstalled);
	KUNIT_EXPECT_TRUE(test, released);

	terminal_job = kunit_kzalloc(test, sizeof(*terminal_job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, terminal_job);
	terminal_job->session = &session;
	rk_mpp_activation_init(terminal_job);
	terminal = terminal_job->current_activation;
	terminal->selected_hw = terminal_hw;
	terminal->generation = 3;
	terminal->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	released = rk_mpp_activation_release_selected_hw(terminal);
	KUNIT_EXPECT_FALSE(test, released);
	terminal->slot_state = RK_MPP_ACTIVATION_CLAIMED;
	terminal->transition_reason = RK_MPP_TRANSITION_IRQ;
	released = rk_mpp_activation_release_selected_hw(terminal);
	KUNIT_EXPECT_FALSE(test, released);
	terminal->slot_state = RK_MPP_ACTIVATION_QUARANTINED;
	terminal->closure.state =
		RK_MPP_ACTIVATION_CLOSURE_QUARANTINED;
	released = rk_mpp_activation_release_selected_hw(terminal);
	KUNIT_EXPECT_FALSE(test, released);
	memset(&terminal->closure, 0, sizeof(terminal->closure));
	terminal->slot_state = RK_MPP_ACTIVATION_RETIRED;
	terminal->transition_reason =
		RK_MPP_TRANSITION_START_FAILURE;
	terminal->closure.observation.kind =
		RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED;
	terminal->closure.observation.valid = true;
	terminal->closure.state =
		RK_MPP_ACTIVATION_CLOSURE_RETIRED;
	released = rk_mpp_activation_release_selected_hw(terminal);
	KUNIT_ASSERT_TRUE(test, released);
	KUNIT_EXPECT_TRUE(test, completion_done(&terminal_hw->released));
}

static void rk_mpp_hw_take_spurious_irq_kunit(struct kunit *test)
{
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_hw *hw;
	u32 irq_status = 0;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	hw->irq_status = 0x1234;

	KUNIT_EXPECT_PTR_EQ(test,
			    rk_mpp_hw_take_active_job(hw,
						      RK_MPP_TRANSITION_REMOVE,
						      &irq_status, &claim),
			    NULL);
	KUNIT_EXPECT_EQ(test, irq_status, 0x1234U);
	KUNIT_EXPECT_EQ(test, hw->irq_status, 0U);
}

static void rk_mpp_irq_register_lease_kunit(struct kunit *test)
{
	struct rk_mpp_activation_ref active_ref = {};
	struct rk_mpp_irq_register_lease lease = {};
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *job;
	unsigned long flags;
	bool lease_current;
	bool moved;
	u32 irq_status = 0;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	hw->regs_live_count = 1;
	refcount_set(&job->refs, 1);
	rk_mpp_activation_init(job);
	job->current_activation->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	job->current_activation->generation = 7;
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&hw->active_ref,
						    job->current_activation));

	KUNIT_ASSERT_EQ(test, rk_mpp_hw_publish_register_lease(hw, 7), 0);
	raw_spin_lock_irqsave(&hw->regs_lock, flags);
	lease_current =
		rk_mpp_hw_irq_register_lease_snapshot_locked(hw, &lease);
	KUNIT_EXPECT_TRUE(test, lease_current);
	KUNIT_EXPECT_EQ(test, lease.register_epoch, 0ULL);
	KUNIT_EXPECT_EQ(test, lease.register_generation, 7ULL);
	rk_mpp_hw_record_irq_status(hw, &lease, 0x1234);
	raw_spin_unlock_irqrestore(&hw->regs_lock, flags);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_take_irq_status(hw, &irq_status));
	KUNIT_EXPECT_EQ(test, irq_status, 0x1234U);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_take_irq_status(hw, &irq_status));

	raw_spin_lock_irqsave(&hw->regs_lock, flags);
	rk_mpp_hw_record_irq_status(hw, &lease, 0x5678);
	raw_spin_unlock_irqrestore(&hw->regs_lock, flags);
	rk_mpp_hw_invalidate_register_lease(hw, 3);
	irq_status = U32_MAX;
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_take_irq_status(hw, &irq_status));
	KUNIT_EXPECT_EQ(test, irq_status, 0U);
	KUNIT_EXPECT_EQ(test, hw->register_reset_epoch, 3ULL);

	KUNIT_ASSERT_EQ(test, rk_mpp_hw_publish_register_lease(hw, 8), 0);
	raw_spin_lock_irqsave(&hw->regs_lock, flags);
	lease_current =
		rk_mpp_hw_irq_register_lease_snapshot_locked(hw, &lease);
	KUNIT_EXPECT_FALSE(test, lease_current);
	raw_spin_unlock_irqrestore(&hw->regs_lock, flags);

	KUNIT_ASSERT_EQ(test, rk_mpp_hw_publish_register_lease(hw, 0), 0);
	raw_spin_lock_irqsave(&hw->regs_lock, flags);
	lease_current =
		rk_mpp_hw_irq_register_lease_snapshot_locked(hw, &lease);
	KUNIT_EXPECT_TRUE(test, lease_current);
	KUNIT_EXPECT_EQ(test, lease.register_epoch, 3ULL);
	KUNIT_EXPECT_EQ(test, lease.register_generation, 0ULL);
	raw_spin_unlock_irqrestore(&hw->regs_lock, flags);
	spin_lock_irqsave(&hw->lock, flags);
	moved = rk_mpp_activation_ref_move(&active_ref, &hw->active_ref);
	spin_unlock_irqrestore(&hw->lock, flags);
	KUNIT_ASSERT_TRUE(test, moved);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_ref_put(&active_ref));
}

static noinline_for_stack void
rk_mpp_activation_retry_quarantine_subtest(struct kunit *test)
{
	struct rk_mpp_activation_ref quarantine_ref = {};
	struct rk_mpp_activation_retry_token token = {};
	struct rk_mpp_activation_claim_token cleanup_claim = {};
	struct rk_mpp_cluster_recovery_result group = {
		.reset_effect = RK_MPP_RESET_TRANSLATIONS_LOST,
		.quiesced = true,
		.reusable = true,
	};
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session;
	struct rk_mpp_hw *hw;
	struct rk_mpp_hw *ccu;
	struct device *hw_dev;
	struct device *ccu_dev;
	struct rk_mpp_job *job;
	struct rk_mpp_activation *initial;
	struct rk_mpp_activation *successor;
	struct rk_mpp_activation *claimed;
	unsigned long flags;
	u64 generation;
	bool cleanup_ready = false;
	bool committed;
	bool finished;
	int ret;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	session = kunit_kzalloc(test, sizeof(*session), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	ccu = rk_mpp_kunit_alloc_hw(test, true);
	KUNIT_ASSERT_NOT_NULL(test, ccu);
	hw_dev = kunit_kzalloc(test, sizeof(*hw_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hw_dev);
	ccu_dev = kunit_kzalloc(test, sizeof(*ccu_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_dev);
	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	successor = kunit_kzalloc(test, sizeof(*successor), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, successor);

	device_initialize(hw_dev);
	hw_dev->init_name = "kunit-phase3j-core";
	hw_dev->release = rk_mpp_kunit_device_release;
	ret = kunit_add_action_or_reset(test, rk_mpp_kunit_put_device, hw_dev);
	KUNIT_ASSERT_EQ(test, ret, 0);
	device_initialize(ccu_dev);
	ccu_dev->init_name = "kunit-phase3j-ccu";
	ccu_dev->release = rk_mpp_kunit_device_release;
	ret = kunit_add_action_or_reset(test, rk_mpp_kunit_put_device, ccu_dev);
	KUNIT_ASSERT_EQ(test, ret, 0);

	rk_mpp_service_state_init(srv);
	session->srv = srv;
	mutex_init(&session->lock);
	hw->srv = srv;
	hw->match = &rk_mpp_rkvdec2_core;
	hw->dev = hw_dev;
	hw->online = true;
	ccu->srv = srv;
	ccu->match = &rk_mpp_rkvdec2_ccu;
	ccu->dev = ccu_dev;
	ccu->online = true;

	job->session = session;
	refcount_set(&job->refs, 1);
	rk_mpp_hw_get(ccu);
	rk_mpp_activation_init(job);
	rk_mpp_job_resources(job)->rkvdec_ccu = ccu;
	initial = job->current_activation;
	initial->selected_hw = hw;
	rk_mpp_hw_get(hw);
	rk_mpp_activation_storage_init(successor, job);
	spin_lock_irqsave(&hw->lock, flags);
	generation = rk_mpp_hw_install_active_locked(hw, job);
	spin_unlock_irqrestore(&hw->lock, flags);
	KUNIT_ASSERT_NE(test, generation, 0ULL);
	mutex_lock(&srv->sched_lock);
	session->rkvdec_dispatch_owner = initial;
	mutex_unlock(&srv->sched_lock);

	mutex_lock(&ccu->ccu_recovery_lock);
	mutex_lock(&hw->run_lock);
	committed = rk_mpp_hw_commit_active_retry(hw, job, initial,
						  successor, &group, &token);
	KUNIT_EXPECT_TRUE(test, committed);
	if (!committed)
		goto out_unlock;
	KUNIT_EXPECT_EQ(test, refcount_read(&initial->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&successor->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 3);
	KUNIT_EXPECT_PTR_EQ(test, initial->selected_hw, hw);
	KUNIT_EXPECT_PTR_EQ(test, successor->selected_hw, hw);
	KUNIT_EXPECT_PTR_EQ(test, token.ref.activation, initial);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.activation, successor);

	finished = rk_mpp_activation_finish_retry(hw, &token, -EIO, NULL);
	KUNIT_EXPECT_FALSE(test, finished);
	KUNIT_EXPECT_TRUE(test, rk_mpp_activation_ref_empty(&token.ref));
	KUNIT_EXPECT_EQ(test, initial->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_QUARANTINED);
	KUNIT_EXPECT_FALSE(test, list_empty(&initial->quarantine_link));
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->quarantine_count), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&initial->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&successor->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 3);
	KUNIT_EXPECT_TRUE(test, hw->recovery_failed);
	KUNIT_EXPECT_TRUE(test, ccu->recovery_failed);

	spin_lock_irqsave(&hw->lock, flags);
	claimed =
		rk_mpp_hw_claim_active_locked(hw, successor,
					      successor->generation,
					      RK_MPP_TRANSITION_START_FAILURE,
					      &cleanup_claim);
	spin_unlock_irqrestore(&hw->lock, flags);
	KUNIT_EXPECT_PTR_EQ(test, claimed, successor);
	if (claimed != successor)
		goto out_unlock;
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &cleanup_claim,
					     RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED,
					     0, false, 0);
	KUNIT_EXPECT_TRUE(test, finished);
	if (!finished)
		goto out_unlock;
	cleanup_ready = true;
out_unlock:
	mutex_unlock(&hw->run_lock);
	mutex_unlock(&ccu->ccu_recovery_lock);
	if (!cleanup_ready)
		return;
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_claim_put(&cleanup_claim));
	KUNIT_EXPECT_EQ(test, refcount_read(&successor->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 2);
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_release_selected_hw(successor));
	KUNIT_EXPECT_PTR_EQ(test, successor->selected_hw, NULL);
	KUNIT_EXPECT_PTR_EQ(test, initial->selected_hw, hw);

	rk_mpp_scheduler_release_session(job);
	KUNIT_EXPECT_PTR_EQ(test, session->rkvdec_dispatch_owner, NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 2);
	rk_mpp_job_resources(job)->rkvdec_ccu = NULL;
	rk_mpp_hw_put(ccu);
	KUNIT_EXPECT_EQ(test, refcount_read(&ccu->refs), 1);

	mutex_lock(&srv->quarantine_lock);
	quarantine_ref.activation = initial;
	quarantine_ref.generation = initial->generation;
	list_del_init(&initial->quarantine_link);
	atomic_dec(&srv->quarantine_count);
	mutex_unlock(&srv->quarantine_lock);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_ref_put(&quarantine_ref));
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->quarantine_count), 0);
	KUNIT_EXPECT_EQ(test, refcount_read(&initial->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&successor->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
}

static void rk_mpp_hw_prepare_active_retry_kunit(struct kunit *test)
{
	static const struct iommu_domain_ops iommu_ops;
	struct rk_mpp_service *srv;
	struct rk_mpp_session session = {};
	struct iommu_domain domain = {
		.ops = &iommu_ops,
	};
	struct rk_mpp_hw *hw;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_job *job0;
	struct rk_mpp_job *job1;
	struct rk_mpp_activation *initial;
	struct rk_mpp_activation *successor;
	struct rk_mpp_activation *successor2;
	struct rk_mpp_activation_retry_token token = {};
	struct rk_mpp_activation_retry_token token2 = {};
	struct rk_mpp_activation_ref initial_inspection = {};
	struct rk_mpp_activation_ref successor_inspection = {};
	struct rk_mpp_activation_claim_token fault_claim = {};
	struct rk_mpp_activation_claim_token cleanup_claim = {};
	struct rk_mpp_activation_claim_token timeout_claim = {};
	struct rk_mpp_cluster_recovery_result *group;
	struct rk_mpp_cluster_recovery_result *bad_group;
	struct rk_mpp_cluster_recovery_result *core;
	struct rk_mpp_cluster_recovery_result *core2;
	struct rk_mpp_job *fault_job;
	bool committed;
	bool consumed;
	bool finished;
	bool marked;
	bool ready;
	bool released;
	bool restored;
	bool taken;
	struct rk_mpp_activation *claimed;
	unsigned long flags;
	u64 installed;

	srv = rk_mpp_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	ccu = rk_mpp_kunit_alloc_hw(test, true);
	KUNIT_ASSERT_NOT_NULL(test, ccu);
	session.srv = srv;
	job0 = kunit_kzalloc(test, sizeof(*job0), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job0);
	job1 = kunit_kzalloc(test, sizeof(*job1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job1);
	group = kunit_kzalloc(test, sizeof(*group), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, group);
	bad_group = kunit_kzalloc(test, sizeof(*bad_group), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bad_group);
	core = kunit_kzalloc(test, sizeof(*core), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, core);
	core2 = kunit_kzalloc(test, sizeof(*core2), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, core2);
	group->reset_effect = RK_MPP_RESET_TRANSLATIONS_LOST;
	group->reset_epoch = 41;
	group->dma_group_count = 2;
	group->dma_group_refresh_count = 2;
	group->quiesced = true;
	group->reusable = true;
	*bad_group = *group;
	bad_group->quiesced = false;
	core->reset_effect = RK_MPP_RESET_TRANSLATIONS_LOST;
	core->reset_epoch = 42;
	core->quiesced = true;
	core->reusable = true;
	core2->reset_effect = RK_MPP_RESET_TERMINALLY_ISOLATED;
	core2->reset_epoch = 43;
	core2->quiesced = true;

	/*
	 * Give both objects the back-pointers and locks probe would, so a
	 * path that starts using one fails an expectation instead of
	 * dereferencing a zeroed fixture.
	 */
	hw->srv = srv;
	ccu->srv = srv;
	mutex_init(&session.lock);
	hw->iommu_domain = &domain;
	refcount_set(&hw->refs, 1);
	job0->session = &session;
	job1->session = &session;
	refcount_set(&job0->refs, 1);
	refcount_set(&job1->refs, 1);
	hw->activation_generation_seq = 7;
	rk_mpp_activation_init(job0);
	rk_mpp_activation_init(job1);
	initial = job0->current_activation;
	successor = rk_mpp_activation_alloc_successor(job0);
	KUNIT_ASSERT_NOT_NULL(test, successor);
	successor2 = rk_mpp_activation_alloc_successor(job0);
	if (!successor2) {
		rk_mpp_activation_free_unpublished(successor);
		KUNIT_FAIL_AND_ABORT(test, "failed to allocate retry successor");
	}
	initial->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	initial->resource_state = RK_MPP_ACTIVATION_RESOURCES_OWNED;
	initial->selected_hw = hw;
	rk_mpp_job_resources(job0)->rkvdec_ccu = ccu;
	rk_mpp_job_resources(job0)->rkvdec_stream_addr = 0x12345678;
	job1->current_activation->selected_hw = hw;
	rk_mpp_hw_get(hw);
	initial->generation = 7;
	initial->watchdog_deadline = 123;
	initial->watchdog_deadline_valid = true;
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&hw->active_ref, initial));
	session.rkvdec_dispatch_owner = initial;
	hw->irq_status = 0x1234;
	hw->iommu_fault_pending = true;
	hw->iommu_fault_generation = 7;
	job1->current_activation->closure.state =
		RK_MPP_ACTIVATION_CLOSURE_PENDING;
	released = rk_mpp_activation_storage_released(job1->current_activation);
	KUNIT_EXPECT_FALSE(test, released);
	spin_lock_irqsave(&hw->lock, flags);
	installed = rk_mpp_activation_install_locked(hw, job1->current_activation);
	spin_unlock_irqrestore(&hw->lock, flags);
	KUNIT_EXPECT_EQ(test, installed, 0ULL);
	KUNIT_EXPECT_EQ(test, hw->activation_generation_seq, 7ULL);
	job1->current_activation->slot_state = RK_MPP_ACTIVATION_CLAIMED;
	job1->current_activation->transition_reason = RK_MPP_TRANSITION_IRQ;
	released = rk_mpp_activation_storage_released(job1->current_activation);
	KUNIT_EXPECT_FALSE(test, released);
	job1->current_activation->slot_state = RK_MPP_ACTIVATION_UNINSTALLED;
	job1->current_activation->transition_reason = RK_MPP_TRANSITION_NONE;
	memset(&job1->current_activation->closure, 0,
	       sizeof(job1->current_activation->closure));

	mutex_lock(&hw->run_lock);
	ready = rk_mpp_hw_active_retry_ready(hw, job1, job1->current_activation);
	KUNIT_EXPECT_FALSE(test, ready);
	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_hw_active_retry_ready(hw, job0, initial));
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.activation, initial);
	KUNIT_EXPECT_EQ(test, initial->generation, 7ULL);
	KUNIT_EXPECT_EQ(test, initial->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SLOTTED);
	KUNIT_EXPECT_EQ(test, initial->transition_reason,
			(enum rk_mpp_activation_transition_reason)
			RK_MPP_TRANSITION_NONE);
	KUNIT_EXPECT_PTR_EQ(test, initial->selected_hw, hw);
	KUNIT_EXPECT_TRUE(test, initial->watchdog_deadline_valid);
	KUNIT_EXPECT_EQ(test, hw->irq_status, 0x1234U);
	KUNIT_EXPECT_TRUE(test, hw->iommu_fault_pending);
	KUNIT_EXPECT_EQ(test, hw->iommu_fault_generation, 7ULL);
	KUNIT_EXPECT_PTR_EQ(test, session.rkvdec_dispatch_owner, initial);
	KUNIT_EXPECT_PTR_EQ(test, job0->current_activation, initial);

	committed = rk_mpp_hw_commit_active_retry(hw, job0, initial,
						  successor, bad_group,
						  &token);
	KUNIT_EXPECT_FALSE(test, committed);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.activation, initial);
	KUNIT_EXPECT_PTR_EQ(test, job0->current_activation, initial);
	KUNIT_EXPECT_PTR_EQ(test, session.rkvdec_dispatch_owner, initial);
	KUNIT_EXPECT_EQ(test, hw->activation_generation_seq, 7ULL);
	KUNIT_EXPECT_PTR_EQ(test, token.ref.activation, NULL);
	KUNIT_EXPECT_EQ(test, token.ref.generation, 0ULL);
	bad_group->quiesced = true;
	bad_group->reusable = false;
	committed = rk_mpp_hw_commit_active_retry(hw, job0, initial,
						  successor, bad_group,
						  &token);
	KUNIT_EXPECT_FALSE(test, committed);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.activation, initial);
	KUNIT_EXPECT_PTR_EQ(test, job0->current_activation, initial);
	KUNIT_EXPECT_EQ(test, hw->activation_generation_seq, 7ULL);
	KUNIT_EXPECT_PTR_EQ(test, token.ref.activation, NULL);
	KUNIT_EXPECT_EQ(test, token.ref.generation, 0ULL);

	committed = rk_mpp_hw_commit_active_retry(hw, job0, initial,
						  successor, group, &token);
	KUNIT_EXPECT_TRUE(test, committed);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.activation, successor);
	KUNIT_EXPECT_PTR_EQ(test, job0->current_activation, successor);
	KUNIT_EXPECT_PTR_EQ(test, session.rkvdec_dispatch_owner, successor);
	KUNIT_EXPECT_EQ(test, initial->generation, 7ULL);
	KUNIT_EXPECT_EQ(test, initial->watchdog_deadline, 123UL);
	KUNIT_EXPECT_TRUE(test, initial->watchdog_deadline_valid);
	KUNIT_EXPECT_EQ(test, initial->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SUPERSEDED);
	KUNIT_EXPECT_EQ(test, initial->resource_state,
			(enum rk_mpp_activation_resource_state)
			RK_MPP_ACTIVATION_RESOURCES_HANDED_OFF);
	KUNIT_EXPECT_EQ(test, successor->resource_state,
			(enum rk_mpp_activation_resource_state)
			RK_MPP_ACTIVATION_RESOURCES_OWNED);
	KUNIT_EXPECT_EQ(test, initial->resources.rkvdec_stream_addr, 0U);
	KUNIT_EXPECT_EQ(test, successor->resources.rkvdec_stream_addr,
			0x12345678U);
	KUNIT_EXPECT_EQ(test, initial->transition_reason,
			(enum rk_mpp_activation_transition_reason)
			RK_MPP_TRANSITION_RETRY_REPLACED);
	KUNIT_EXPECT_EQ(test, initial->closure.state,
			(enum rk_mpp_activation_closure_state)
			RK_MPP_ACTIVATION_CLOSURE_PENDING);
	KUNIT_EXPECT_TRUE(test, initial->closure.group.valid);
	KUNIT_EXPECT_EQ(test, initial->closure.group.result.reset_epoch, 41ULL);
	KUNIT_EXPECT_PTR_EQ(test, token.ref.activation, initial);
	KUNIT_EXPECT_EQ(test, token.ref.generation, 7ULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&initial->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&successor->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&job0->refs), 3);
	released = rk_mpp_activation_storage_released(initial);
	KUNIT_EXPECT_FALSE(test, released);
	KUNIT_EXPECT_EQ(test, successor->generation, 8ULL);
	KUNIT_EXPECT_EQ(test, successor->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SLOTTED);
	KUNIT_EXPECT_EQ(test, successor->transition_reason,
			(enum rk_mpp_activation_transition_reason)
			RK_MPP_TRANSITION_NONE);
	KUNIT_EXPECT_PTR_EQ(test, successor->selected_hw, hw);
	KUNIT_EXPECT_EQ(test, hw->activation_generation_seq, 8ULL);
	KUNIT_EXPECT_EQ(test, successor->watchdog_deadline, 0UL);
	KUNIT_EXPECT_FALSE(test, successor->watchdog_deadline_valid);
	KUNIT_EXPECT_EQ(test, hw->irq_status, 0U);
	KUNIT_EXPECT_FALSE(test, hw->iommu_fault_pending);
	KUNIT_EXPECT_EQ(test, hw->iommu_fault_generation, 0ULL);
	taken = rk_mpp_hw_take_active_if_generation(hw, &token.ref, NULL,
						    &timeout_claim);
	KUNIT_EXPECT_FALSE(test, taken);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.activation, successor);
	marked = rk_mpp_hw_mark_iommu_fault(hw);
	KUNIT_EXPECT_TRUE(test, marked);
	KUNIT_EXPECT_EQ(test, hw->iommu_fault_generation, 8ULL);
	fault_job = rk_mpp_hw_take_iommu_fault_job(hw, &consumed,
						   &fault_claim);
	KUNIT_EXPECT_TRUE(test, consumed);
	KUNIT_EXPECT_PTR_EQ(test, fault_job, job0);
	spin_lock_irqsave(&hw->lock, flags);
	restored = rk_mpp_hw_restore_active_locked(hw, &fault_claim);
	if (restored) {
		hw->iommu_fault_pending = true;
		hw->iommu_fault_generation =
			rk_mpp_hw_active_generation_locked(hw);
	}
	spin_unlock_irqrestore(&hw->lock, flags);
	KUNIT_EXPECT_TRUE(test, restored);
	token.ref.generation = 6;
	spin_lock_irqsave(&hw->lock, flags);
	finished = rk_mpp_activation_finish_retry_locked(hw, &token, 0, core);
	spin_unlock_irqrestore(&hw->lock, flags);
	KUNIT_EXPECT_FALSE(test, finished);
	KUNIT_EXPECT_PTR_EQ(test, token.ref.activation, initial);
	KUNIT_EXPECT_EQ(test, token.ref.generation, 6ULL);
	KUNIT_EXPECT_EQ(test, initial->closure.state,
			(enum rk_mpp_activation_closure_state)
			RK_MPP_ACTIVATION_CLOSURE_PENDING);
	KUNIT_EXPECT_FALSE(test, initial->closure.core.valid);
	token.ref.generation = 7;
	released = rk_mpp_activation_ref_get(&initial_inspection, initial);
	KUNIT_ASSERT_TRUE(test, released);
	finished = rk_mpp_activation_finish_retry(hw, &token, 0, core);
	KUNIT_EXPECT_TRUE(test, finished);
	KUNIT_EXPECT_PTR_EQ(test, token.ref.activation, NULL);
	KUNIT_EXPECT_EQ(test, token.ref.generation, 0ULL);
	KUNIT_EXPECT_EQ(test, initial->closure.state,
			(enum rk_mpp_activation_closure_state)
			RK_MPP_ACTIVATION_CLOSURE_RETIRED);
	KUNIT_EXPECT_TRUE(test, initial->closure.core.valid);
	KUNIT_EXPECT_EQ(test, initial->closure.core.result.reset_epoch, 42ULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&initial->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&successor->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&job0->refs), 3);
	KUNIT_EXPECT_PTR_EQ(test, initial->selected_hw, NULL);
	KUNIT_EXPECT_PTR_EQ(test, successor->selected_hw, hw);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 2);
	released = rk_mpp_activation_storage_released(initial);
	KUNIT_EXPECT_FALSE(test, released);
	finished = rk_mpp_activation_finish_retry(hw, &token, -EIO, core2);
	KUNIT_EXPECT_FALSE(test, finished);
	KUNIT_EXPECT_EQ(test, initial->closure.core.status, 0);
	KUNIT_EXPECT_EQ(test, initial->closure.core.result.reset_epoch, 42ULL);
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_put(&initial_inspection));
	/* The last external put leaves the job's own reference in place. */
	KUNIT_EXPECT_EQ(test, refcount_read(&initial->refs), 1);
	KUNIT_EXPECT_FALSE(test, list_empty(&initial->job_link));
	KUNIT_EXPECT_TRUE(test, rk_mpp_activation_storage_released(initial));

	committed = rk_mpp_hw_commit_active_retry(hw, job0, successor,
						  successor2, group, &token2);
	KUNIT_EXPECT_TRUE(test, committed);
	KUNIT_EXPECT_EQ(test, refcount_read(&successor->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&successor2->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&job0->refs), 3);
	released = rk_mpp_activation_ref_get(&successor_inspection, successor);
	KUNIT_ASSERT_TRUE(test, released);
	finished = rk_mpp_activation_finish_retry(hw, &token2, -EIO, core2);
	KUNIT_EXPECT_TRUE(test, finished);
	KUNIT_EXPECT_EQ(test, refcount_read(&successor->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&successor2->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&job0->refs), 3);
	KUNIT_EXPECT_PTR_EQ(test, successor->selected_hw, NULL);
	KUNIT_EXPECT_PTR_EQ(test, successor2->selected_hw, hw);
	spin_lock_irqsave(&hw->lock, flags);
	claimed =
		rk_mpp_hw_claim_active_locked(hw, successor2,
					      successor2->generation,
					      RK_MPP_TRANSITION_START_FAILURE,
					      &cleanup_claim);
	spin_unlock_irqrestore(&hw->lock, flags);
	KUNIT_ASSERT_PTR_EQ(test, claimed, successor2);
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &cleanup_claim,
					     RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED,
					     0, false, 0);
	KUNIT_ASSERT_TRUE(test, finished);
	mutex_unlock(&hw->run_lock);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_claim_put(&cleanup_claim));
	KUNIT_EXPECT_PTR_NE(test, successor2, initial);
	KUNIT_EXPECT_PTR_NE(test, successor2, successor);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.activation, NULL);
	KUNIT_EXPECT_PTR_EQ(test, job0->current_activation, successor2);
	KUNIT_EXPECT_EQ(test, successor->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SUPERSEDED);
	KUNIT_EXPECT_EQ(test, successor->transition_reason,
			(enum rk_mpp_activation_transition_reason)
			RK_MPP_TRANSITION_RETRY_REPLACED);
	KUNIT_EXPECT_EQ(test, successor->closure.state,
			(enum rk_mpp_activation_closure_state)
			RK_MPP_ACTIVATION_CLOSURE_RETIRED);
	KUNIT_EXPECT_EQ(test, successor->closure.group.result.reset_epoch,
			41ULL);
	KUNIT_EXPECT_TRUE(test, successor->closure.core.valid);
	KUNIT_EXPECT_EQ(test, successor->closure.core.status, -EIO);
	KUNIT_EXPECT_EQ(test, successor->closure.core.result.reset_epoch, 43ULL);
	KUNIT_EXPECT_FALSE(test, successor->closure.core.result.reusable);
	released = rk_mpp_activation_storage_released(successor);
	KUNIT_EXPECT_FALSE(test, released);
	KUNIT_EXPECT_EQ(test, successor2->generation, 9ULL);
	KUNIT_EXPECT_FALSE(test, hw->iommu_fault_pending);
	KUNIT_EXPECT_EQ(test, hw->iommu_fault_generation, 0ULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 2);
	KUNIT_EXPECT_PTR_NE(test, successor2, initial);
	KUNIT_EXPECT_PTR_NE(test, successor2, successor);
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_put(&successor_inspection));

	mutex_lock(&hw->run_lock);
	rk_mpp_hw_refresh_iommu(hw, job0, true);
	mutex_unlock(&hw->run_lock);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->iommu_refresh_count), 1);

	/*
	 * Only a reset of the core may replay the Rockchip enable sequence,
	 * which takes the MMU through paging off. The provider rejects the
	 * device-less core, so the restore shows as -ENODEV and its absence
	 * as the counted flush.
	 */
	hw->srv = srv;
	mutex_init(&srv->dma_group_lock);
	hw->iommu_provider = RK_MPP_IOMMU_ROCKCHIP;
	mutex_lock(&hw->run_lock);
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_refresh_iommu(hw, job0, true), -ENODEV);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->iommu_refresh_count), 1);
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_refresh_iommu(hw, job0, false), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->iommu_refresh_count), 2);
	mutex_unlock(&hw->run_lock);
	hw->iommu_provider = RK_MPP_IOMMU_NONE;
	hw->srv = NULL;

	hw->iommu_domain = NULL;
	mutex_lock(&hw->run_lock);
	rk_mpp_hw_refresh_iommu(hw, job0, true);
	mutex_unlock(&hw->run_lock);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->iommu_refresh_count), 2);

	rk_mpp_scheduler_release_session(job0);
	KUNIT_EXPECT_PTR_EQ(test, session.rkvdec_dispatch_owner, NULL);
	memset(&successor2->resources, 0, sizeof(successor2->resources));
	successor2->resource_state = RK_MPP_ACTIVATION_RESOURCES_DRAINED;
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_release_selected_hw(successor2));
	released = rk_mpp_activation_release_selected_hw(job1->current_activation);
	KUNIT_ASSERT_TRUE(test, released);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 0);
	KUNIT_EXPECT_EQ(test, refcount_read(&initial->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&successor2->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&job0->refs), 1);
	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_job_activation_storage_released(job0));
	rk_mpp_job_release_activation_storage(job0);
	rk_mpp_activation_retry_quarantine_subtest(test);
}

static void rk_mpp_iommu_fault_generation_kunit(struct kunit *test)
{
	struct rk_mpp_activation_ref active_ref = {};
	struct rk_mpp_activation_claim_token fault_claim = {};
	struct rk_mpp_activation_claim_token irq_claim = {};
	struct rk_mpp_cluster_recovery_result recovery = {
		.reset_effect = RK_MPP_RESET_TERMINALLY_ISOLATED,
		.quiesced = true,
	};
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *target;
	struct rk_mpp_job *replacement;
	struct rk_mpp_job *taken;
	bool consumed = false;
	bool fault_pending = false;
	bool finished;
	bool queued;
	bool restored;
	bool moved;
	u32 irq_status = 0;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	target = kunit_kzalloc(test, sizeof(*target), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, target);
	replacement = kunit_kzalloc(test, sizeof(*replacement), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, replacement);


	rk_mpp_activation_init(target);
	refcount_set(&target->refs, 1);
	target->current_activation->selected_hw = hw;
	target->current_activation->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	target->current_activation->generation = 1;
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&hw->active_ref,
						    target->current_activation));
	hw->irq_status = 0x1234;
	KUNIT_ASSERT_TRUE(test, rk_mpp_hw_mark_iommu_fault(hw));
	KUNIT_EXPECT_TRUE(test, hw->iommu_fault_pending);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_mark_iommu_fault(hw));
	taken = rk_mpp_hw_take_irq_job(hw, &irq_status, &fault_pending,
				       &irq_claim);
	KUNIT_EXPECT_PTR_EQ(test, taken, NULL);
	KUNIT_EXPECT_TRUE(test, fault_pending);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.activation, target->current_activation);
	KUNIT_EXPECT_EQ(test, hw->irq_status, 0x1234U);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_is_idle(hw));
	taken = rk_mpp_hw_take_iommu_fault_job(hw, &consumed, &fault_claim);
	KUNIT_EXPECT_TRUE(test, consumed);
	KUNIT_EXPECT_PTR_EQ(test, taken, target);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.activation, NULL);
	KUNIT_EXPECT_EQ(test, target->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_CLAIMED);
	KUNIT_EXPECT_EQ(test, target->current_activation->transition_reason,
			(enum rk_mpp_activation_transition_reason)
			RK_MPP_TRANSITION_IOMMU_FAULT);
	KUNIT_EXPECT_FALSE(test, hw->iommu_fault_pending);
	KUNIT_EXPECT_EQ(test, hw->iommu_fault_generation, 0ULL);
	spin_lock_irq(&hw->lock);
	restored = rk_mpp_hw_restore_active_locked(hw, &fault_claim);
	if (restored) {
		hw->iommu_fault_pending = true;
		hw->iommu_fault_generation =
			rk_mpp_hw_active_generation_locked(hw);
	}
	spin_unlock_irq(&hw->lock);
	KUNIT_ASSERT_TRUE(test, restored);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.activation, target->current_activation);
	KUNIT_EXPECT_EQ(test, target->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SLOTTED);
	KUNIT_EXPECT_EQ(test, target->current_activation->transition_reason,
			(enum rk_mpp_activation_transition_reason)
			RK_MPP_TRANSITION_NONE);
	KUNIT_EXPECT_TRUE(test, hw->iommu_fault_pending);
	KUNIT_EXPECT_EQ(test, hw->iommu_fault_generation, 1ULL);
	taken = rk_mpp_hw_take_irq_job(hw, &irq_status, &fault_pending,
				       &irq_claim);
	KUNIT_EXPECT_PTR_EQ(test, taken, NULL);
	KUNIT_EXPECT_TRUE(test, fault_pending);
	taken = rk_mpp_hw_take_iommu_fault_job(hw, &consumed, &fault_claim);
	KUNIT_EXPECT_TRUE(test, consumed);
	KUNIT_EXPECT_PTR_EQ(test, taken, target);
	mutex_lock(&hw->run_lock);
	finished = rk_mpp_activation_finish_terminal(hw, NULL, &fault_claim, 0,
						     &recovery, 0, NULL);
	KUNIT_ASSERT_TRUE(test, finished);
	mutex_unlock(&hw->run_lock);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_claim_put(&fault_claim));
	KUNIT_EXPECT_EQ(test, refcount_read(&target->refs), 1);

	hw->iommu_provider = RK_MPP_IOMMU_VSI;
	KUNIT_ASSERT_TRUE(test, rk_mpp_hw_mark_iommu_fault(hw));
	KUNIT_EXPECT_TRUE(test, hw->iommu_fault_pending);
	KUNIT_EXPECT_EQ(test, hw->iommu_fault_generation, 0ULL);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_is_idle(hw));
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_mark_iommu_fault(hw));
	taken = rk_mpp_hw_take_iommu_fault_job(hw, &consumed, &irq_claim);
	KUNIT_EXPECT_TRUE(test, consumed);
	KUNIT_EXPECT_PTR_EQ(test, taken, NULL);
	KUNIT_EXPECT_FALSE(test, hw->iommu_fault_pending);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_is_idle(hw));

	rk_mpp_activation_init(replacement);
	refcount_set(&replacement->refs, 1);
	replacement->current_activation->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	replacement->current_activation->generation = 2;
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&hw->active_ref,
						    replacement->current_activation));
	queued = schedule_delayed_work(&hw->timeout_work,
				       msecs_to_jiffies(60000));
	KUNIT_ASSERT_TRUE(test, queued);

	rk_mpp_hw_iommu_fault_work(&hw->iommu_fault_work);

	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.activation,
			    replacement->current_activation);
	KUNIT_EXPECT_EQ(test, replacement->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SLOTTED);
	KUNIT_EXPECT_EQ(test, replacement->current_activation->transition_reason,
			(enum rk_mpp_activation_transition_reason)
			RK_MPP_TRANSITION_NONE);
	KUNIT_EXPECT_FALSE(test, hw->iommu_fault_pending);
	KUNIT_EXPECT_EQ(test, hw->iommu_fault_generation, 0ULL);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&hw->timeout_work));
	kunit_release_action(test, rk_mpp_kunit_cancel_hw_work, hw);
	spin_lock_irq(&hw->lock);
	moved = rk_mpp_activation_ref_move(&active_ref, &hw->active_ref);
	spin_unlock_irq(&hw->lock);
	KUNIT_ASSERT_TRUE(test, moved);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_ref_put(&active_ref));
}

static void rk_mpp_timeout_target_replacement_kunit(struct kunit *test)
{
	struct rk_mpp_activation_ref active_ref = {};
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *target;
	struct rk_mpp_job *replacement;
	unsigned long deadline;
	bool moved;
	u64 generation;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	target = kunit_kzalloc(test, sizeof(*target), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, target);
	replacement = kunit_kzalloc(test, sizeof(*replacement), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, replacement);

	refcount_set(&target->refs, 1);
	refcount_set(&replacement->refs, 1);
	hw->activation_generation_seq = 2;
	rk_mpp_activation_init(target);
	rk_mpp_activation_init(replacement);
	target->current_activation->slot_state = RK_MPP_ACTIVATION_CLAIMED;
	target->current_activation->transition_reason = RK_MPP_TRANSITION_IRQ;
	target->current_activation->generation = 1;
	replacement->current_activation->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	target->current_activation->selected_hw = hw;
	replacement->current_activation->selected_hw = hw;
	replacement->current_activation->generation = 2;
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&hw->active_ref,
						    replacement->current_activation));
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&hw->timeout_ref,
						    target->current_activation));

	rk_mpp_hw_timeout_work(&hw->timeout_work.work);

	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.activation,
			    replacement->current_activation);
	KUNIT_EXPECT_EQ(test, replacement->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SLOTTED);
	KUNIT_EXPECT_EQ(test, replacement->current_activation->transition_reason,
			(enum rk_mpp_activation_transition_reason)
			RK_MPP_TRANSITION_NONE);
	KUNIT_EXPECT_PTR_EQ(test, hw->timeout_ref.activation, NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&target->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&replacement->refs), 2);
	KUNIT_EXPECT_EQ(test,
			refcount_read(&replacement->current_activation->refs), 2);

	rk_mpp_hw_schedule_timeout(hw);
	KUNIT_EXPECT_PTR_EQ(test, hw->timeout_ref.activation,
			    replacement->current_activation);
	KUNIT_EXPECT_EQ(test, hw->timeout_ref.generation, 2ULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&replacement->refs), 3);
	KUNIT_EXPECT_EQ(test,
			refcount_read(&replacement->current_activation->refs), 3);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&hw->timeout_work));

	/* A worker left over from the job before finds a watchdog not yet due. */
	rk_mpp_hw_timeout_work(&hw->timeout_work.work);
	KUNIT_EXPECT_EQ(test, replacement->current_activation->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SLOTTED);
	KUNIT_EXPECT_PTR_EQ(test, hw->timeout_ref.activation,
			    replacement->current_activation);
	KUNIT_EXPECT_EQ(test, refcount_read(&replacement->refs), 3);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&hw->timeout_work));

	/*
	 * Cancel and restore the watchdog for the same activation, as
	 * rk_mpp_hw_abort_job() does for a job it does not own. The deadline
	 * must stay where the activation put it: a restore that re-armed a
	 * fresh window would let an unrelated session postpone this job's
	 * watchdog forever.
	 */
	deadline = replacement->current_activation->watchdog_deadline;
	KUNIT_EXPECT_TRUE(test,
			  replacement->current_activation->watchdog_deadline_valid);
	rk_mpp_hw_cancel_timeout_sync(hw);
	KUNIT_EXPECT_PTR_EQ(test, hw->timeout_ref.activation, NULL);
	rk_mpp_hw_schedule_timeout(hw);
	KUNIT_EXPECT_EQ(test, replacement->current_activation->watchdog_deadline,
			deadline);
	KUNIT_EXPECT_EQ(test, replacement->current_activation->generation, 2ULL);
	KUNIT_EXPECT_TRUE(test,
			  replacement->current_activation->watchdog_deadline_valid);

	rk_mpp_hw_cancel_timeout_sync(hw);
	KUNIT_EXPECT_PTR_EQ(test, hw->timeout_ref.activation, NULL);
	generation = replacement->current_activation->generation;
	KUNIT_EXPECT_EQ(test, generation, 2ULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&replacement->refs), 2);
	kunit_release_action(test, rk_mpp_kunit_cancel_hw_work, hw);
	spin_lock_irq(&hw->lock);
	moved = rk_mpp_activation_ref_move(&active_ref, &hw->active_ref);
	spin_unlock_irq(&hw->lock);
	KUNIT_ASSERT_TRUE(test, moved);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_ref_put(&active_ref));
	KUNIT_EXPECT_EQ(test, refcount_read(&replacement->refs), 1);
	KUNIT_EXPECT_EQ(test,
			refcount_read(&replacement->current_activation->refs), 1);
}

static void rk_mpp_kunit_device_release(struct device *dev)
{
}

static void rk_mpp_hw_abort_ccu_dependents_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_cluster *cluster;
	struct device_node *ccu_node;
	struct rk_mpp_session *session;
	struct device *ccu_dev;
	struct device *core0_dev;
	struct device *core1_dev;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_hw *core0;
	struct rk_mpp_hw *core1;
	struct rk_mpp_job *queued;
	struct rk_mpp_job *active;
	int ret;

	srv = rk_mpp_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	cluster = kunit_kzalloc(test, sizeof(*cluster), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cluster);
	ccu_node = kunit_kzalloc(test, sizeof(*ccu_node), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_node);
	session = kunit_kzalloc(test, sizeof(*session), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	ccu_dev = kunit_kzalloc(test, sizeof(*ccu_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_dev);
	core0_dev = kunit_kzalloc(test, sizeof(*core0_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, core0_dev);
	core1_dev = kunit_kzalloc(test, sizeof(*core1_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, core1_dev);
	queued = kunit_kzalloc(test, sizeof(*queued), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, queued);
	active = kunit_kzalloc(test, sizeof(*active), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, active);
	ccu = rk_mpp_kunit_alloc_hw(test, true);
	KUNIT_ASSERT_NOT_NULL(test, ccu);
	core0 = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, core0);
	core1 = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, core1);

	device_initialize(ccu_dev);
	ccu_dev->of_node = ccu_node;
	ccu_dev->init_name = "kunit-rkvdec2-ccu";
	ccu_dev->release = rk_mpp_kunit_device_release;
	ret = kunit_add_action_or_reset(test, rk_mpp_kunit_put_device,
					ccu_dev);
	KUNIT_ASSERT_EQ(test, ret, 0);
	device_initialize(core0_dev);
	core0_dev->init_name = "kunit-rkvdec2-core0";
	core0_dev->release = rk_mpp_kunit_device_release;
	ret = kunit_add_action_or_reset(test, rk_mpp_kunit_put_device,
					core0_dev);
	KUNIT_ASSERT_EQ(test, ret, 0);
	device_initialize(core1_dev);
	core1_dev->init_name = "kunit-rkvdec2-core1";
	core1_dev->release = rk_mpp_kunit_device_release;
	ret = kunit_add_action_or_reset(test, rk_mpp_kunit_put_device,
					core1_dev);
	KUNIT_ASSERT_EQ(test, ret, 0);
	pm_runtime_set_active(core1_dev);
	pm_runtime_enable(core1_dev);
	pm_runtime_get_noresume(core1_dev);
	ret = kunit_add_action_or_reset(test, rk_mpp_kunit_pm_runtime_disable,
					core1_dev);
	KUNIT_ASSERT_EQ(test, ret, 0);
	atomic_set(&srv->queued_job_count, 1);

	session->srv = srv;
	session->active_job_count = 2;
	mutex_init(&session->lock);
	INIT_LIST_HEAD(&session->imports);
	INIT_LIST_HEAD(&session->active_jobs);
	init_waitqueue_head(&session->wait);
	refcount_set(&session->refs, 1);

	ccu->dev = ccu_dev;
	ccu->srv = srv;
	ccu->match = &rk_mpp_rkvdec2_ccu;
	refcount_set(&ccu->refs, 1);
	INIT_LIST_HEAD(&ccu->link);

	core0->dev = core0_dev;
	core0->srv = srv;
	core0->ccu_node = ccu_node;
	core0->match = &rk_mpp_rkvdec2_core;
	core0->online = true;
	core0->terminally_stopped = true;
	refcount_set(&core0->refs, 2);
	INIT_LIST_HEAD(&core0->link);

	core1->dev = core1_dev;
	core1->srv = srv;
	core1->ccu_node = ccu_node;
	core1->match = &rk_mpp_rkvdec2_core;
	core1->online = true;
	core1->terminally_stopped = true;
	refcount_set(&core1->refs, 2);
	INIT_LIST_HEAD(&core1->link);

	list_add_tail(&core0->link, &srv->hw_list);
	list_add_tail(&core1->link, &srv->hw_list);

	queued->session = session;
	rk_mpp_activation_init(queued);
	queued->current_activation->selected_hw = core0;
	queued->state = RK_MPP_JOB_ACTIVE;
	queued->result = -EINPROGRESS;
	refcount_set(&queued->refs, 2);
	INIT_LIST_HEAD(&queued->link);
	INIT_LIST_HEAD(&queued->session_link);
	INIT_LIST_HEAD(&queued->sched_link);
	INIT_LIST_HEAD(&queued->rkvdec_ccu_node);
	list_add_tail(&queued->session_link, &session->active_jobs);
	list_add_tail(&queued->sched_link, &srv->queued_jobs);
	atomic_set(&core0->queued_job_count, 1);

	active->session = session;
	rk_mpp_activation_init(active);
	active->current_activation->selected_hw = core1;
	active->state = RK_MPP_JOB_ACTIVE;
	active->result = -EINPROGRESS;
	refcount_set(&active->refs, 1);
	INIT_LIST_HEAD(&active->link);
	INIT_LIST_HEAD(&active->session_link);
	INIT_LIST_HEAD(&active->sched_link);
	INIT_LIST_HEAD(&active->rkvdec_ccu_node);
	list_add_tail(&active->session_link, &session->active_jobs);
	active->current_activation->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	active->current_activation->generation = 1;
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&core1->active_ref,
						    active->current_activation));

	core0->recovery_failed = true;
	mutex_lock(&ccu->ccu_recovery_lock);
	rk_mpp_hw_abort_ccu_active_dependents(ccu, core0, -EIO, NULL);
	cancel_work_sync(&srv->sched_work);
	core0->recovery_failed = false;

	KUNIT_EXPECT_FALSE(test, list_empty(&queued->sched_link));
	KUNIT_EXPECT_EQ(test, queued->result, -EINPROGRESS);
	KUNIT_EXPECT_EQ(test, refcount_read(&core0->refs), 2);
	KUNIT_EXPECT_PTR_EQ(test, core1->active_ref.activation, NULL);
	KUNIT_EXPECT_EQ(test, active->result, -EIO);
	KUNIT_EXPECT_PTR_EQ(test, active->current_activation->selected_hw, NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&active->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&core1->refs), 1);
	mutex_unlock(&ccu->ccu_recovery_lock);

	/*
	 * Shutdown ends a HARD-CCU chain only while the coordinator lists a
	 * job.  An idle coordinator, like a SOFT or direct core, is left to the
	 * plain per-core abort and its peers keep their queued work.
	 */
	cluster->coordinator = ccu;
	cluster->member_type = RK_MPP_DEVICE_RKVDEC;
	WRITE_ONCE(ccu->cluster, cluster);
	mutex_lock(&srv->hw_lock);
	ccu->online = true;
	list_add_tail(&ccu->link, &srv->hw_list);
	mutex_unlock(&srv->hw_lock);
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_shutdown_hard_ccu(core1), 0);
	core1->rkvdec_ccu_mode = RK_MPP_RKVDEC_CCU_MODE_HARD;
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_shutdown_hard_ccu(core1), 0);
	core1->rkvdec_ccu_mode = 0;
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_shutdown_hard_ccu(ccu), 0);
	mutex_lock(&srv->hw_lock);
	list_del_init(&ccu->link);
	ccu->online = false;
	mutex_unlock(&srv->hw_lock);
	WRITE_ONCE(ccu->cluster, NULL);
	KUNIT_EXPECT_FALSE(test, mutex_is_locked(&ccu->ccu_recovery_lock));
	KUNIT_EXPECT_EQ(test, refcount_read(&ccu->refs), 1);
	KUNIT_EXPECT_FALSE(test, list_empty(&queued->sched_link));
	KUNIT_EXPECT_EQ(test, queued->result, -EINPROGRESS);

	mutex_lock(&ccu->ccu_recovery_lock);
	ret = rk_mpp_hw_abort_ccu_dependents(ccu, NULL, -ENODEV,
					     RK_MPP_TRANSITION_REMOVE);
	KUNIT_EXPECT_EQ(test, ret, 0);
	mutex_unlock(&ccu->ccu_recovery_lock);
	flush_work(&srv->sched_work);

	KUNIT_EXPECT_TRUE(test, list_empty(&srv->queued_jobs));
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->queued_job_count), 0);
	KUNIT_EXPECT_TRUE(test, list_empty(&queued->sched_link));
	KUNIT_EXPECT_FALSE(test, list_empty(&queued->session_link));
	KUNIT_EXPECT_EQ(test, queued->state,
			(enum rk_mpp_job_state)RK_MPP_JOB_DONE);
	KUNIT_EXPECT_EQ(test, queued->result, -ENODEV);
	KUNIT_EXPECT_PTR_EQ(test, queued->current_activation->selected_hw, NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&queued->refs), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&core0->queued_job_count), 0);
	KUNIT_EXPECT_EQ(test, refcount_read(&core0->refs), 1);

	KUNIT_EXPECT_PTR_EQ(test, core1->active_ref.activation, NULL);
	KUNIT_EXPECT_TRUE(test, list_empty(&active->sched_link));
	KUNIT_EXPECT_FALSE(test, list_empty(&active->session_link));
	KUNIT_EXPECT_EQ(test, active->state,
			(enum rk_mpp_job_state)RK_MPP_JOB_DONE);
	KUNIT_EXPECT_EQ(test, active->result, -EIO);
	KUNIT_EXPECT_PTR_EQ(test, active->current_activation->selected_hw, NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&active->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&core1->refs), 1);
	KUNIT_EXPECT_EQ(test, session->active_job_count, 2U);

	list_del_init(&queued->session_link);
	list_del_init(&active->session_link);
	list_del_init(&core0->link);
	list_del_init(&core1->link);
	kunit_release_action(test, rk_mpp_kunit_pm_runtime_disable,
			     core1_dev);
	kunit_release_action(test, rk_mpp_kunit_put_device, core1_dev);
	kunit_release_action(test, rk_mpp_kunit_put_device, core0_dev);
	kunit_release_action(test, rk_mpp_kunit_put_device, ccu_dev);
}

static void rk_mpp_core_counter_kunit(struct kunit *test)
{
	atomic_t counters[RK_MPP_DEBUG_CLIENT_COUNT]
			 [RK_MPP_CORE_COUNTER_COUNT];
	atomic64_t counters_ns[RK_MPP_DEBUG_CLIENT_COUNT]
			      [RK_MPP_CORE_COUNTER_COUNT];
	atomic64_t max_ns[RK_MPP_DEBUG_CLIENT_COUNT]
			 [RK_MPP_CORE_COUNTER_COUNT];
	struct rk_mpp_hw *hw;
	u32 client;
	u32 i;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	hw->match = &rk_mpp_rkvenc2_core;
	hw->core_id = 1;
	for (client = 0; client < RK_MPP_DEBUG_CLIENT_COUNT; client++) {
		for (i = 0; i < RK_MPP_CORE_COUNTER_COUNT; i++) {
			atomic_set(&counters[client][i], 0);
			atomic64_set(&counters_ns[client][i], 0);
			atomic64_set(&max_ns[client][i], 0);
		}
	}

	KUNIT_EXPECT_EQ(test, rk_mpp_core_counter_index(hw), 1);
	rk_mpp_count_core(counters, hw);
	rk_mpp_count_core_ns(counters_ns, hw, 100, false);
	rk_mpp_count_core_ns(max_ns, hw, 7, true);
	rk_mpp_count_core_ns(max_ns, hw, 3, true);
	KUNIT_EXPECT_EQ(test,
			atomic_read(&counters[RK_MPP_DEBUG_CLIENT_RKVENC][1]),
			1);
	KUNIT_EXPECT_EQ(test,
			atomic64_read(&counters_ns
				      [RK_MPP_DEBUG_CLIENT_RKVENC][1]),
			100LL);
	KUNIT_EXPECT_EQ(test,
			atomic64_read(&max_ns[RK_MPP_DEBUG_CLIENT_RKVENC][1]),
			7LL);

	hw->match = &rk_mpp_rkvdec2_core;
	hw->core_id = 2;
	KUNIT_EXPECT_EQ(test, rk_mpp_core_counter_index(hw), 2);
	rk_mpp_count_core(counters, hw);
	rk_mpp_count_core_ns(counters_ns, hw, 50, false);
	rk_mpp_count_core_ns(max_ns, hw, 9, true);
	KUNIT_EXPECT_EQ(test,
			atomic_read(&counters[RK_MPP_DEBUG_CLIENT_RKVDEC][2]),
			1);
	KUNIT_EXPECT_EQ(test,
			atomic64_read(&counters_ns
				      [RK_MPP_DEBUG_CLIENT_RKVDEC][2]),
			50LL);
	KUNIT_EXPECT_EQ(test,
			atomic64_read(&max_ns[RK_MPP_DEBUG_CLIENT_RKVDEC][2]),
			9LL);

	hw->match = &rk_mpp_av1_core;
	hw->core_id = 0;
	KUNIT_EXPECT_EQ(test, rk_mpp_core_counter_index(hw), 0);
	rk_mpp_count_core(counters, hw);
	rk_mpp_count_core_ns(counters_ns, hw, 25, false);
	KUNIT_EXPECT_EQ(test,
			atomic_read(&counters[RK_MPP_DEBUG_CLIENT_AV1][0]), 1);
	KUNIT_EXPECT_EQ(test,
			atomic64_read(&counters_ns
				      [RK_MPP_DEBUG_CLIENT_AV1][0]),
			25LL);

	hw->core_id = RK_MPP_CORE_COUNTER_COUNT;
	KUNIT_EXPECT_EQ(test, rk_mpp_core_counter_index(hw), -EINVAL);
	rk_mpp_count_core(counters, hw);
	rk_mpp_count_core_ns(counters_ns, hw, 1000, false);

	hw->core_id = -1;
	KUNIT_EXPECT_EQ(test, rk_mpp_core_counter_index(hw), -EINVAL);
	rk_mpp_count_core(counters, hw);
	rk_mpp_count_core_ns(counters_ns, hw, 1000, false);

	hw->match = &rk_mpp_rkvenc2_ccu;
	hw->core_id = 0;
	KUNIT_EXPECT_EQ(test, rk_mpp_core_counter_index(hw), -EINVAL);
	rk_mpp_count_core(counters, hw);
	rk_mpp_count_core_ns(counters_ns, hw, 1000, false);
}

static void rk_mpp_hw_select_rotation_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session session = {
		.client_type = RK_MPP_DEVICE_RKVENC,
	};
	struct rk_mpp_hw *hw0;
	struct rk_mpp_hw *hw1;
	struct rk_mpp_hw *hw2;
	struct rk_mpp_hw *selected;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	session.srv = srv;
	mutex_init(&srv->hw_lock);
	INIT_LIST_HEAD(&srv->hw_list);
	hw0 = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw0);
	hw1 = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw1);
	hw2 = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw2);

	hw0->match = &rk_mpp_rkvenc2_core;
	hw0->core_id = 0;
	hw0->online = true;
	hw1->match = &rk_mpp_rkvenc2_core;
	hw1->core_id = 1;
	hw1->online = true;
	hw2->match = &rk_mpp_rkvenc2_core;
	hw2->core_id = 2;
	hw2->online = true;
	refcount_set(&hw0->refs, 1);
	refcount_set(&hw1->refs, 1);
	refcount_set(&hw2->refs, 1);
	INIT_LIST_HEAD(&hw0->link);
	INIT_LIST_HEAD(&hw1->link);
	INIT_LIST_HEAD(&hw2->link);
	list_add_tail(&hw0->link, &srv->hw_list);
	list_add_tail(&hw1->link, &srv->hw_list);
	list_add_tail(&hw2->link, &srv->hw_list);

	selected = rk_mpp_hw_get_for_session(&session, true);
	KUNIT_EXPECT_PTR_EQ(test, selected, hw0);
	KUNIT_EXPECT_EQ(test, srv->core_select_seq, 1U);
	rk_mpp_hw_put(selected);

	selected = rk_mpp_hw_get_for_session(&session, true);
	KUNIT_EXPECT_PTR_EQ(test, selected, hw1);
	KUNIT_EXPECT_EQ(test, srv->core_select_seq, 2U);
	rk_mpp_hw_put(selected);

	selected = rk_mpp_hw_get_for_session(&session, true);
	KUNIT_EXPECT_PTR_EQ(test, selected, hw2);
	KUNIT_EXPECT_EQ(test, srv->core_select_seq, 3U);
	rk_mpp_hw_put(selected);

	srv->core_select_seq = 2;
	atomic_set(&hw2->queued_job_count, 1);
	selected = rk_mpp_hw_get_for_session(&session, true);
	KUNIT_EXPECT_PTR_EQ(test, selected, hw0);
	KUNIT_EXPECT_EQ(test, srv->core_select_seq, 1U);
	rk_mpp_hw_put(selected);
	atomic_set(&hw2->queued_job_count, 0);

	srv->core_select_seq = 2;
	selected = rk_mpp_hw_get_for_session(&session, false);
	KUNIT_EXPECT_PTR_EQ(test, selected, hw0);
	KUNIT_EXPECT_EQ(test, srv->core_select_seq, 2U);
	rk_mpp_hw_put(selected);

	srv->core_select_seq = 0;
	hw0->recovery_failed = true;
	selected = rk_mpp_hw_get_for_session(&session, true);
	KUNIT_EXPECT_PTR_EQ(test, selected, hw1);
	KUNIT_EXPECT_EQ(test, srv->core_select_seq, 2U);
	rk_mpp_hw_put(selected);
}

static void rk_mpp_scheduler_skips_recovery_failed_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session;
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *job;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	session = kunit_kzalloc(test, sizeof(*session), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_mpp_activation_init(job);

	session->srv = srv;
	hw->online = true;
	hw->recovery_failed = true;
	job->session = session;
	job->current_activation->selected_hw = hw;
	mutex_init(&srv->sched_lock);
	INIT_LIST_HEAD(&srv->queued_jobs);
	INIT_LIST_HEAD(&job->sched_link);
	INIT_LIST_HEAD(&job->abort_link);
	list_add_tail(&job->sched_link, &srv->queued_jobs);
	atomic_set(&hw->queued_job_count, 1);
	atomic_set(&srv->queued_job_count, 1);

	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_scheduler_take_job(srv), NULL);
	KUNIT_EXPECT_FALSE(test, list_empty(&srv->queued_jobs));

	hw->recovery_failed = false;
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_scheduler_take_job(srv), job);
	KUNIT_EXPECT_TRUE(test, list_empty(&srv->queued_jobs));
	KUNIT_EXPECT_EQ(test, atomic_read(&hw->queued_job_count), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->queued_job_count), 0);
}

static void rk_mpp_scheduler_session_start_order_kunit(struct kunit *test)
{
	struct rk_mpp_activation_claim_token active_claim = {};
	struct rk_mpp_activation_claim_token job1_claim = {};
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session_a;
	struct rk_mpp_session *session_b;
	struct rk_mpp_hw *busy_hw;
	struct rk_mpp_hw *idle_hw;
	struct rk_mpp_job *active;
	struct rk_mpp_job *job1;
	struct rk_mpp_job *job2;
	struct rk_mpp_job *other;
	struct rk_mpp_activation *claimed;
	unsigned long flags;
	bool finished;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	session_a = kunit_kzalloc(test, sizeof(*session_a), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session_a);
	session_b = kunit_kzalloc(test, sizeof(*session_b), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session_b);
	busy_hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, busy_hw);
	idle_hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, idle_hw);
	active = kunit_kzalloc(test, sizeof(*active), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, active);
	job1 = kunit_kzalloc(test, sizeof(*job1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job1);
	job2 = kunit_kzalloc(test, sizeof(*job2), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job2);
	other = kunit_kzalloc(test, sizeof(*other), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, other);

	mutex_init(&session_a->lock);
	mutex_init(&session_b->lock);
	session_a->srv = srv;
	session_a->client_type = RK_MPP_DEVICE_RKVDEC;
	session_b->srv = srv;
	session_b->client_type = RK_MPP_DEVICE_RKVDEC;
	busy_hw->online = true;
	rk_mpp_activation_init(active);
	refcount_set(&active->refs, 1);
	active->current_activation->selected_hw = busy_hw;
	active->current_activation->generation = 1;
	active->current_activation->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&busy_hw->active_ref,
						    active->current_activation));
	idle_hw->online = true;
	mutex_init(&srv->sched_lock);
	INIT_LIST_HEAD(&srv->queued_jobs);

	job1->session = session_a;
	job1->client_type = RK_MPP_DEVICE_RKVDEC;
	refcount_set(&job1->refs, 1);
	rk_mpp_activation_init(job1);
	job1->current_activation->selected_hw = busy_hw;
	job2->session = session_a;
	job2->client_type = RK_MPP_DEVICE_RKVDEC;
	rk_mpp_activation_init(job2);
	job2->current_activation->selected_hw = idle_hw;
	other->session = session_b;
	other->client_type = RK_MPP_DEVICE_RKVDEC;
	rk_mpp_activation_init(other);
	other->current_activation->selected_hw = idle_hw;
	INIT_LIST_HEAD(&job1->sched_link);
	INIT_LIST_HEAD(&job2->sched_link);
	INIT_LIST_HEAD(&other->sched_link);
	INIT_LIST_HEAD(&job1->abort_link);
	INIT_LIST_HEAD(&job2->abort_link);
	INIT_LIST_HEAD(&other->abort_link);
	list_add_tail(&job1->sched_link, &srv->queued_jobs);
	list_add_tail(&job2->sched_link, &srv->queued_jobs);
	list_add_tail(&other->sched_link, &srv->queued_jobs);
	atomic_set(&busy_hw->queued_job_count, 1);
	atomic_set(&idle_hw->queued_job_count, 2);
	atomic_set(&srv->queued_job_count, 3);

	/*
	 * job2's core is free, but job1 of the same session is still queued
	 * behind a busy core: job2 must not overtake it, while session_b's
	 * job on the free core may run.
	 */
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_scheduler_take_job(srv), other);
	KUNIT_EXPECT_PTR_EQ(test, session_b->rkvdec_dispatch_owner,
			    other->current_activation);
	rk_mpp_scheduler_release_session(other);
	KUNIT_EXPECT_PTR_EQ(test, session_b->rkvdec_dispatch_owner, NULL);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_scheduler_take_job(srv), NULL);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->queued_job_count), 2);

	/*
	 * Once the head job can start, no later decode job from that session
	 * may overlap it. Runtime evidence showed that even in-order dual-core
	 * overlap can corrupt references, so only another session may use the
	 * second decoder core until job1 completes.
	 */
	spin_lock_irqsave(&busy_hw->lock, flags);
	claimed = rk_mpp_hw_claim_active_locked(busy_hw, active->current_activation,
						0, RK_MPP_TRANSITION_START_FAILURE,
						&active_claim);
	spin_unlock_irqrestore(&busy_hw->lock, flags);
	KUNIT_ASSERT_PTR_EQ(test, claimed, active->current_activation);
	mutex_lock(&busy_hw->run_lock);
	finished =
		rk_mpp_kunit_finish_observed(busy_hw, NULL,
					     &active_claim,
			RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED, 0, false, 0);
	KUNIT_ASSERT_TRUE(test, finished);
	mutex_unlock(&busy_hw->run_lock);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_claim_put(&active_claim));
	KUNIT_EXPECT_EQ(test, refcount_read(&active->refs), 1);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_scheduler_take_job(srv), job1);
	KUNIT_EXPECT_PTR_EQ(test, session_a->rkvdec_dispatch_owner,
			    job1->current_activation);
	KUNIT_EXPECT_FALSE(test, rk_mpp_dispatch_lease_released(job1));
	KUNIT_EXPECT_TRUE(test, rk_mpp_dispatch_lease_released(job2));
	/* A queued sibling cannot release the active job's session lease. */
	rk_mpp_scheduler_release_session(job2);
	KUNIT_EXPECT_PTR_EQ(test, session_a->rkvdec_dispatch_owner,
			    job1->current_activation);
	job1->current_activation->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	job1->current_activation->generation = 2;
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&busy_hw->active_ref,
						    job1->current_activation));
	list_add_tail(&other->sched_link, &srv->queued_jobs);
	atomic_inc(&idle_hw->queued_job_count);
	atomic_inc(&srv->queued_job_count);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_scheduler_take_job(srv), other);
	KUNIT_EXPECT_PTR_EQ(test, session_b->rkvdec_dispatch_owner,
			    other->current_activation);
	rk_mpp_scheduler_release_session(other);
	KUNIT_EXPECT_PTR_EQ(test, session_b->rkvdec_dispatch_owner, NULL);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_scheduler_take_job(srv), NULL);

	spin_lock_irqsave(&busy_hw->lock, flags);
	claimed = rk_mpp_hw_claim_active_locked(busy_hw, job1->current_activation,
						0, RK_MPP_TRANSITION_IRQ,
						&job1_claim);
	spin_unlock_irqrestore(&busy_hw->lock, flags);
	KUNIT_ASSERT_PTR_EQ(test, claimed, job1->current_activation);
	mutex_lock(&busy_hw->run_lock);
	finished =
		rk_mpp_kunit_finish_observed(busy_hw, NULL,
					     &job1_claim,
			RK_MPP_ACTIVATION_OBSERVATION_IRQ_ACCEPTED,
			1, false, -EOPNOTSUPP);
	KUNIT_ASSERT_TRUE(test, finished);
	mutex_unlock(&busy_hw->run_lock);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_claim_put(&job1_claim));
	KUNIT_EXPECT_EQ(test, refcount_read(&job1->refs), 1);
	rk_mpp_scheduler_release_session(job1);
	KUNIT_EXPECT_PTR_EQ(test, session_a->rkvdec_dispatch_owner, NULL);
	KUNIT_EXPECT_TRUE(test, rk_mpp_dispatch_lease_released(job1));
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_scheduler_take_job(srv), job2);
	KUNIT_EXPECT_PTR_EQ(test, session_a->rkvdec_dispatch_owner,
			    job2->current_activation);
	rk_mpp_scheduler_release_session(job2);
	KUNIT_EXPECT_PTR_EQ(test, session_a->rkvdec_dispatch_owner, NULL);
	KUNIT_EXPECT_TRUE(test, list_empty(&srv->queued_jobs));
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->queued_job_count), 0);
}

static void rk_mpp_rkvdec2_wait_bus_idle_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_hw *hw;
	bool checked = true;
	u32 *regs;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	regs = kunit_kzalloc(test,
			     RK_MPP_RKVDEC_DEBUG_INT_BASE + sizeof(u32),
			     GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);

	hw->srv = srv;
	hw->regs[0] = (void __iomem *)regs;
	hw->reg_size[0] = RK_MPP_RKVDEC_DEBUG_INT_BASE + sizeof(u32);

	/* Unpowered cores must not be touched or counted. */
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_wait_bus_idle(hw, &checked),
			-EOPNOTSUPP);
	KUNIT_EXPECT_FALSE(test, checked);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->rkvdec_bus_not_idle_count), 0);

	atomic_set(&hw->power_count, 1);
	regs[RK_MPP_RKVDEC_DEBUG_INT_BASE / sizeof(u32)] =
		RK_MPP_RKVDEC_DEBUG_BUS_IDLE;
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_wait_bus_idle(hw, &checked), 0);
	KUNIT_EXPECT_TRUE(test, checked);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->rkvdec_bus_not_idle_count), 0);

	regs[RK_MPP_RKVDEC_DEBUG_INT_BASE / sizeof(u32)] = 0;
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_wait_bus_idle(hw, &checked),
			-ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, checked);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->rkvdec_bus_not_idle_count), 1);
}

static void rk_mpp_explicit_iova_affinity_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session;
	struct rk_mpp_job *job;
	struct rk_mpp_hw *other;
	struct rk_mpp_hw *original;
	struct rk_mpp_hw *rebound;
	struct device *map_dev;
	struct device *other_dev;
	bool released;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	session = kunit_kzalloc(test, sizeof(*session), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	map_dev = kunit_kzalloc(test, sizeof(*map_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, map_dev);
	other_dev = kunit_kzalloc(test, sizeof(*other_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, other_dev);
	other = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, other);
	original = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, original);
	rebound = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, rebound);

	device_initialize(map_dev);
	map_dev->release = rk_mpp_kunit_device_release;
	device_initialize(other_dev);
	other_dev->release = rk_mpp_kunit_device_release;
	mutex_init(&srv->hw_lock);
	INIT_LIST_HEAD(&srv->hw_list);
	session->srv = srv;
	session->client_type = RK_MPP_DEVICE_RKVENC;
	mutex_init(&session->lock);
	mutex_init(&session->explicit_map_lock);
	job->session = session;
	rk_mpp_activation_init(job);
	job->client_type = RK_MPP_DEVICE_RKVENC;
	job->flags = MPP_FLAGS_REG_FD_NO_TRANS;
	job->state = RK_MPP_JOB_STAGED;

	other->dev = other_dev;
	other->match = &rk_mpp_rkvenc2_core;
	other->core_id = 1;
	other->online = true;
	refcount_set(&other->refs, 1);
	INIT_LIST_HEAD(&other->link);
	list_add_tail(&other->link, &srv->hw_list);

	original->dev = map_dev;
	original->match = &rk_mpp_rkvenc2_core;
	original->core_id = 0;
	original->online = true;
	refcount_set(&original->refs, 1);
	INIT_LIST_HEAD(&original->link);
	list_add_tail(&original->link, &srv->hw_list);

	KUNIT_EXPECT_EQ(test, rk_mpp_job_select_hw(job), -ENODEV);
	KUNIT_EXPECT_PTR_EQ(test, job->current_activation->selected_hw, NULL);

	session->explicit_map_dev = get_device(map_dev);
	KUNIT_EXPECT_EQ(test, rk_mpp_job_select_hw(job), 0);
	KUNIT_EXPECT_PTR_EQ(test, job->current_activation->selected_hw, original);
	released = rk_mpp_activation_release_selected_hw(job->current_activation);
	KUNIT_ASSERT_TRUE(test, released);
	KUNIT_EXPECT_PTR_EQ(test, job->current_activation->selected_hw, NULL);

	original->online = false;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_select_hw(job), -ENODEV);
	KUNIT_EXPECT_PTR_EQ(test, job->current_activation->selected_hw, NULL);

	rebound->dev = map_dev;
	rebound->match = &rk_mpp_rkvenc2_core;
	rebound->core_id = 2;
	rebound->online = true;
	refcount_set(&rebound->refs, 1);
	INIT_LIST_HEAD(&rebound->link);
	list_add_tail(&rebound->link, &srv->hw_list);

	KUNIT_EXPECT_EQ(test, rk_mpp_job_select_hw(job), 0);
	KUNIT_EXPECT_PTR_EQ(test, job->current_activation->selected_hw, rebound);
	released = rk_mpp_activation_release_selected_hw(job->current_activation);
	KUNIT_ASSERT_TRUE(test, released);
	KUNIT_EXPECT_PTR_EQ(test, job->current_activation->selected_hw, NULL);

	put_device(session->explicit_map_dev);
	put_device(other_dev);
	put_device(map_dev);
}

static void rk_mpp_explicit_iova_validation_kunit(struct kunit *test)
{
	static const u32 initial_iovas[] = {
		0x1000,
		0xfffffff0,
		0x10f0,
	};
	static const int expected[] = {
		0,
		-EOVERFLOW,
		-ERANGE,
	};
	struct rk_mpp_session *session;
	struct rk_mpp_import *import;
	struct rk_mpp_job *job;
	struct rk_mpp_job *offset_jobs[ARRAY_SIZE(expected)];
	struct rk_mpp_hw *hw;
	struct dma_buf *dmabuf;
	struct device *dev;
	u32 *regs;
	u32 i;

	session = kunit_kzalloc(test, sizeof(*session), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	import = kunit_kzalloc(test, sizeof(*import), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, import);
	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	dmabuf = kunit_kzalloc(test, sizeof(*dmabuf), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dmabuf);
	dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev);
	regs = kunit_kcalloc(test, 200, sizeof(*regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	rk_mpp_activation_init(job);

	mutex_init(&session->lock);
	mutex_init(&session->explicit_map_lock);
	INIT_LIST_HEAD(&session->imports);
	session->client_type = RK_MPP_DEVICE_RKVDEC;
	session->explicit_map_dev = dev;
	dmabuf->size = 0x100;
	import->dev = dev;
	import->dmabuf = dmabuf;
	import->iova = 0x1000;
	refcount_set(&import->refs, 1);
	INIT_LIST_HEAD(&import->link);
	list_add_tail(&import->link, &session->imports);
	hw->dev = dev;
	job->session = session;
	job->client_type = RK_MPP_DEVICE_RKVDEC;
	job->current_activation->selected_hw = hw;
	job->trans_count = 1;
	job->reg_builder.image.regs = regs;
	job->reg_builder.image.reg_words = 200;
	job->reg_builder.image.reg_bytes = 200 * sizeof(*regs);

	job->trans_table[0] = 17;
	regs[RK_MPP_RKVDEC_REG_FMT] = RK_MPP_RKVDEC_FMT_H264D;
	regs[17] = 0x1000;
	regs[128] = 0x1080;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_validate_explicit_iovas(job), 0);
	KUNIT_EXPECT_EQ(test, job->import_count, 1U);
	KUNIT_EXPECT_PTR_EQ(test, job->imports[0], import);
	KUNIT_EXPECT_EQ(test, refcount_read(&import->refs), 2);

	/* A custom table cannot omit a known decoder DMA-address register. */
	regs[130] = 0x1100;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_validate_explicit_iovas(job),
			-ERANGE);
	KUNIT_EXPECT_EQ(test, refcount_read(&import->refs), 2);

	regs[130] = 0;
	regs[128] = 0x0fff;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_validate_explicit_iovas(job),
			-ERANGE);
	KUNIT_EXPECT_EQ(test, refcount_read(&import->refs), 2);

	/* NO_TRANS still applies SET_REG_ADDR_OFFSET before final validation. */
	regs[128] = 0x1080;
	regs[17] = 0x1000;
	job->flags = MPP_FLAGS_REG_FD_NO_TRANS;
	job->reg_builder.image.offsets[0] = (struct rk_mpp_reg_offset) {
		.index = 17,
		.offset = 0x20,
	};
	job->reg_builder.image.offset_count = 1;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_translate_reg_image(job), 0);
	KUNIT_EXPECT_EQ(test, regs[17], 0x1020U);
	KUNIT_EXPECT_TRUE(test, job->reg_builder.image.translated);

	job->import_count = 0;
	refcount_dec(&import->refs);
	kfree(job->reg_builder.image.bindings);
	kfree(job->imports);

	/* Repeat NO_TRANS offset validation with no preexisting bindings. */
	for (i = 0; i < ARRAY_SIZE(offset_jobs); i++) {
		u32 *regs;

		offset_jobs[i] = kunit_kzalloc(test, sizeof(*offset_jobs[i]),
					       GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, offset_jobs[i]);
		rk_mpp_activation_init(offset_jobs[i]);
		regs = kunit_kcalloc(test, 200, sizeof(*regs), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, regs);
		offset_jobs[i]->session = session;
		offset_jobs[i]->client_type = RK_MPP_DEVICE_RKVDEC;
		offset_jobs[i]->current_activation->selected_hw = hw;
		offset_jobs[i]->flags = MPP_FLAGS_REG_FD_NO_TRANS;
		offset_jobs[i]->reg_builder.image.regs = regs;
		offset_jobs[i]->reg_builder.image.reg_words = 200;
		offset_jobs[i]->reg_builder.image.reg_bytes = 200 * sizeof(*regs);
		offset_jobs[i]->reg_builder.image.offsets[0] = (struct rk_mpp_reg_offset) {
			.index = 128,
			.offset = 0x20,
		};
		offset_jobs[i]->reg_builder.image.offset_count = 1;
		regs[RK_MPP_RKVDEC_REG_FMT] = RK_MPP_RKVDEC_FMT_H264D;
		regs[128] = initial_iovas[i];

		KUNIT_EXPECT_EQ(test,
				rk_mpp_job_translate_reg_image(offset_jobs[i]),
				expected[i]);
	}

	/* An fd job's offset leaves an empty address register empty. */
	job->flags = 0;
	regs[17] = 0;
	regs[128] = 0;
	job->reg_builder.image.translated = false;
	job->reg_builder.image.bindings = NULL;
	job->reg_builder.image.binding_count = 0;
	job->reg_builder.image.offsets[0].offset = 0x20;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_translate_reg_image(job), 0);
	KUNIT_EXPECT_EQ(test, regs[17], 0U);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.binding_count, 0U);

	/* The successful case began without a binding and retained the final IOVA. */
	KUNIT_EXPECT_EQ(test, offset_jobs[0]->reg_builder.image.regs[128], 0x1020U);
	KUNIT_EXPECT_EQ(test, offset_jobs[0]->reg_builder.image.binding_count, 1U);
	KUNIT_EXPECT_EQ(test, offset_jobs[0]->reg_builder.image.bindings[0].index, 128U);
	KUNIT_EXPECT_EQ(test, offset_jobs[0]->reg_builder.image.bindings[0].offset, 0x20U);
	KUNIT_EXPECT_EQ(test, offset_jobs[0]->import_count, 1U);
	KUNIT_EXPECT_EQ(test, refcount_read(&import->refs), 2);
	KUNIT_EXPECT_EQ(test, offset_jobs[1]->reg_builder.image.regs[128], 0xfffffff0U);
	KUNIT_EXPECT_EQ(test, offset_jobs[2]->reg_builder.image.regs[128], 0x1110U);

	refcount_dec(&import->refs);
	list_del_init(&import->link);
	for (i = 0; i < ARRAY_SIZE(offset_jobs); i++) {
		kfree(offset_jobs[i]->reg_builder.image.bindings);
		kfree(offset_jobs[i]->imports);
	}
}

static void rk_mpp_iommu_fault_match_kunit(struct kunit *test)
{
	struct rk_mpp_iommu_fault_match_fixture {
		struct iommu_domain domain0;
		struct iommu_domain domain1;
		struct iommu_domain domain2;
		struct device_node node0;
		struct device_node node1;
		struct device_node node2;
		struct device iommu_dev;
		struct device master_dev0;
		struct device master_dev1;
		struct rk_mpp_hw hw0;
		struct rk_mpp_hw hw1;
		struct rk_mpp_hw hw2;
	} *fixture;
	struct device *iommu_dev;
	struct rk_mpp_hw *hw0;
	struct rk_mpp_hw *hw1;
	struct rk_mpp_hw *hw2;
	LIST_HEAD(fault_hws);

	fixture = kunit_kzalloc(test, sizeof(*fixture), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fixture);

	iommu_dev = &fixture->iommu_dev;
	iommu_dev->of_node = &fixture->node1;

	hw0 = &fixture->hw0;
	hw0->dev = &fixture->master_dev0;
	hw0->iommu_domain = &fixture->domain0;
	hw0->iommu_node = &fixture->node0;
	hw1 = &fixture->hw1;
	hw1->dev = &fixture->master_dev1;
	hw1->iommu_domain = &fixture->domain0;
	hw1->iommu_node = &fixture->node1;
	hw2 = &fixture->hw2;
	hw2->iommu_domain = &fixture->domain1;
	hw2->iommu_node = &fixture->node1;

	INIT_LIST_HEAD(&hw0->fault_link);
	INIT_LIST_HEAD(&hw1->fault_link);
	INIT_LIST_HEAD(&hw2->fault_link);
	list_add_tail(&hw0->fault_link, &fault_hws);
	list_add_tail(&hw1->fault_link, &fault_hws);
	list_add_tail(&hw2->fault_link, &fault_hws);

	KUNIT_EXPECT_PTR_EQ(test,
			    rk_mpp_iommu_find_fault_hw(&fault_hws,
						       &fixture->domain0,
						       iommu_dev),
			    hw1);

	iommu_dev->of_node = &fixture->node2;
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_mpp_iommu_find_fault_hw(&fault_hws,
						       &fixture->domain0,
						       iommu_dev),
			    NULL);

	KUNIT_EXPECT_PTR_EQ(test,
			    rk_mpp_iommu_find_fault_hw(&fault_hws,
						       &fixture->domain0,
						       &fixture->master_dev1),
			    hw1);

	iommu_dev->of_node = &fixture->node1;
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_mpp_iommu_find_fault_hw(&fault_hws,
						       &fixture->domain1,
						       iommu_dev),
			    hw2);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_mpp_iommu_find_fault_hw(&fault_hws,
						       &fixture->domain0,
						       NULL),
			    hw0);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_mpp_iommu_find_fault_hw(&fault_hws,
						       &fixture->domain2,
						       iommu_dev),
			    NULL);
}

static void rk_mpp_iommu_hard_ccu_fault_target_kunit(struct kunit *test)
{
	struct rk_mpp_iommu_hard_fault_fixture {
		struct iommu_domain domain0;
		struct iommu_domain domain1;
		struct device_node ccu0;
		struct device_node ccu1;
		struct rk_mpp_hw source;
		struct rk_mpp_hw owner;
		struct rk_mpp_hw peer;
		struct rk_mpp_hw other;
		struct rk_mpp_job source_job;
		struct rk_mpp_job owner_job;
		struct rk_mpp_job peer_job;
		struct rk_mpp_job other_job;
	} *fixture;
	struct rk_mpp_hw *source;
	struct rk_mpp_hw *owner;
	struct rk_mpp_hw *peer;
	struct rk_mpp_hw *other;
	struct rk_mpp_hw *target;
	u32 descriptor_iova;
	u32 *link;
	LIST_HEAD(fault_hws);

	fixture = kunit_kzalloc(test, sizeof(*fixture), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fixture);
	source = &fixture->source;
	owner = &fixture->owner;
	peer = &fixture->peer;
	other = &fixture->other;

	source->iommu_domain = &fixture->domain0;
	source->ccu_node = &fixture->ccu0;
	source->rkvdec_ccu_mode = RK_MPP_RKVDEC_CCU_MODE_HARD;
	owner->iommu_domain = &fixture->domain0;
	owner->ccu_node = &fixture->ccu0;
	owner->rkvdec_ccu_mode = RK_MPP_RKVDEC_CCU_MODE_HARD;
	peer->iommu_domain = &fixture->domain0;
	peer->ccu_node = &fixture->ccu0;
	peer->rkvdec_ccu_mode = RK_MPP_RKVDEC_CCU_MODE_HARD;
	other->iommu_domain = &fixture->domain1;
	other->ccu_node = &fixture->ccu1;
	other->rkvdec_ccu_mode = RK_MPP_RKVDEC_CCU_MODE_HARD;

	KUNIT_ASSERT_EQ(test, rk_mpp_kunit_hw_init(test, source, false), 0);
	KUNIT_ASSERT_EQ(test, rk_mpp_kunit_hw_init(test, owner, false), 0);
	KUNIT_ASSERT_EQ(test, rk_mpp_kunit_hw_init(test, peer, false), 0);
	KUNIT_ASSERT_EQ(test, rk_mpp_kunit_hw_init(test, other, false), 0);
	list_add_tail(&source->fault_link, &fault_hws);
	list_add_tail(&owner->fault_link, &fault_hws);
	list_add_tail(&peer->fault_link, &fault_hws);
	list_add_tail(&other->fault_link, &fault_hws);

	link = kunit_kcalloc(test, 2, sizeof(*link), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, link);
	source->regs[RK_MPP_RKVDEC_LINK_REGION] = (void __iomem *)link;
	source->reg_size[RK_MPP_RKVDEC_LINK_REGION] = 2 * sizeof(*link);
	link[RK_MPP_RKVDEC_LINK_CFG_ADDR_BASE / sizeof(*link)] = 0x12345678;
	descriptor_iova = 0xa5a5a5a5;
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_hard_fault_descriptor_iova(source,
							     &descriptor_iova));
	KUNIT_EXPECT_EQ(test, descriptor_iova, 0xa5a5a5a5U);
	source->regs_live_count = 1;
	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_hard_fault_descriptor_iova(source,
							    &descriptor_iova));
	KUNIT_EXPECT_EQ(test, descriptor_iova, 0x12345678U);

	refcount_set(&fixture->owner_job.refs, 1);
	rk_mpp_activation_init(&fixture->owner_job);
	rk_mpp_job_resources(&fixture->owner_job)->rkvdec_ccu_started = true;
	rk_mpp_job_resources(&fixture->owner_job)->rkvdec_link_iova = 0x2000;
	fixture->owner_job.current_activation->generation = 1;
	fixture->owner_job.current_activation->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&owner->active_ref,
						    fixture->owner_job.current_activation));
	refcount_set(&fixture->peer_job.refs, 1);
	rk_mpp_activation_init(&fixture->peer_job);
	rk_mpp_job_resources(&fixture->peer_job)->rkvdec_ccu_started = true;
	rk_mpp_job_resources(&fixture->peer_job)->rkvdec_link_iova = 0x3000;
	fixture->peer_job.current_activation->generation = 2;
	fixture->peer_job.current_activation->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&peer->active_ref,
						    fixture->peer_job.current_activation));
	refcount_set(&fixture->other_job.refs, 1);
	rk_mpp_activation_init(&fixture->other_job);
	rk_mpp_job_resources(&fixture->other_job)->rkvdec_ccu_started = true;
	rk_mpp_job_resources(&fixture->other_job)->rkvdec_link_iova = 0x4000;
	fixture->other_job.current_activation->generation = 3;
	fixture->other_job.current_activation->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&other->active_ref,
						    fixture->other_job.current_activation));

	target = rk_mpp_hard_fault_owner(&fault_hws, source, 0x3000, true);
	KUNIT_EXPECT_PTR_EQ(test, target, peer);
	target = rk_mpp_hard_fault_owner(&fault_hws, source, 0xdead, true);
	KUNIT_EXPECT_PTR_EQ(test, target, owner);
	target = rk_mpp_hard_fault_owner(&fault_hws, source, 0, false);
	KUNIT_EXPECT_PTR_EQ(test, target, owner);

	refcount_set(&fixture->source_job.refs, 1);
	rk_mpp_activation_init(&fixture->source_job);
	rk_mpp_job_resources(&fixture->source_job)->rkvdec_ccu_started = true;
	rk_mpp_job_resources(&fixture->source_job)->rkvdec_link_iova = 0x1000;
	fixture->source_job.current_activation->generation = 4;
	fixture->source_job.current_activation->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&source->active_ref,
						    fixture->source_job.current_activation));
	target = rk_mpp_hard_fault_owner(&fault_hws, source, 0x1000, true);
	KUNIT_EXPECT_PTR_EQ(test, target, source);

	source->rkvdec_ccu_mode = RK_MPP_RKVDEC_CCU_MODE_SOFT;
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_hard_fault_descriptor_iova(source,
							     &descriptor_iova));
	target = rk_mpp_hard_fault_owner(&fault_hws, source, 0x3000, true);
	KUNIT_EXPECT_PTR_EQ(test, target, source);

	KUNIT_EXPECT_TRUE(test, rk_mpp_kunit_put_active_ref(source));
	KUNIT_EXPECT_TRUE(test, rk_mpp_kunit_put_active_ref(owner));
	KUNIT_EXPECT_TRUE(test, rk_mpp_kunit_put_active_ref(peer));
	KUNIT_EXPECT_TRUE(test, rk_mpp_kunit_put_active_ref(other));
}

static void rk_mpp_poll_irq_check_size_kunit(struct kunit *test)
{
	u32 base = sizeof(struct rk_mpp_rkvenc_poll_slice_cfg);

	KUNIT_EXPECT_EQ(test, rk_mpp_poll_irq_check_size(1, base + 4), 0);
	KUNIT_EXPECT_EQ(test, rk_mpp_poll_irq_check_size(8, base + 32), 0);
	KUNIT_EXPECT_EQ(test, rk_mpp_poll_irq_check_size(1, base + 8), 0);

	KUNIT_EXPECT_EQ(test, rk_mpp_poll_irq_check_size(0, base), -EINVAL);
	KUNIT_EXPECT_EQ(test, rk_mpp_poll_irq_check_size(-1, base), -EINVAL);
	KUNIT_EXPECT_EQ(test, rk_mpp_poll_irq_check_size(1, base - 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, rk_mpp_poll_irq_check_size(1, base), -EINVAL);
	KUNIT_EXPECT_EQ(test, rk_mpp_poll_irq_check_size(S32_MAX, base),
			-EINVAL);
}

static void rk_mpp_poll_request_limit_kunit(struct kunit *test)
{
	struct rk_mpp_job job = {};

	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_check_poll_request(&job,
						      MPP_CMD_POLL_HW_FINISH), 0);
	job.poll_cnt = 1;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_check_poll_request(&job,
						      MPP_CMD_POLL_HW_FINISH),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_check_poll_request(&job,
						      MPP_CMD_POLL_HW_IRQ),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_check_poll_request(&job,
						      MPP_CMD_SET_REG_READ), 0);
}

static void rk_mpp_poll_interrupt_result_kunit(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test,
			rk_mpp_poll_interrupt_result(-ERESTARTSYS, false),
			-ERESTARTSYS);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_poll_interrupt_result(-ERESTARTSYS, true),
			-EINTR);
	KUNIT_EXPECT_EQ(test, rk_mpp_poll_interrupt_result(-EIO, true), -EIO);
	KUNIT_EXPECT_EQ(test, rk_mpp_poll_interrupt_result(0, true), 0);

	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_cmd_restart_unsafe(MPP_CMD_TRANS_FD_TO_IOVA));
	KUNIT_EXPECT_TRUE(test, rk_mpp_cmd_restart_unsafe(MPP_CMD_RELEASE_FD));
	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_cmd_restart_unsafe(MPP_CMD_RESET_SESSION));
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_cmd_restart_unsafe(MPP_CMD_POLL_HW_FINISH));
}

/*
 * A refused job must leave the rest of its batch alone: the completion another
 * session is waiting for is still collected, and the refusal is what the ioctl
 * reports.
 */
static void rk_mpp_batch_refused_job_kunit(struct kunit *test)
{
	struct rk_mpp_batch_state batch = {};
	struct rk_mpp_session *sessions[2];
	struct rk_mpp_job *jobs[3];
	struct rk_mpp_service *srv;
	struct rk_mpp_job *refused, *poller, *finished;
	u32 i;

	srv = rk_mpp_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	for (i = 0; i < ARRAY_SIZE(sessions); i++) {
		sessions[i] = kunit_kzalloc(test, sizeof(*sessions[i]),
					    GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, sessions[i]);
		sessions[i]->srv = srv;
		mutex_init(&sessions[i]->lock);
		init_waitqueue_head(&sessions[i]->wait);
		INIT_LIST_HEAD(&sessions[i]->active_jobs);
	}
	for (i = 0; i < ARRAY_SIZE(jobs); i++) {
		jobs[i] = kunit_kzalloc(test, sizeof(*jobs[i]), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, jobs[i]);
		jobs[i]->session = sessions[!!i];
		jobs[i]->session_initialized = true;
		refcount_set(&jobs[i]->refs, 2);
		rk_mpp_activation_init(jobs[i]);
	}
	refused = jobs[0];
	poller = jobs[1];
	finished = jobs[2];

	/* A session reset overtook this one while it was being collected. */
	refused->set_cnt = 1;
	refused->poll_cnt = 1;
	sessions[0]->state_seq = 1;

	poller->poll_cnt = 1;
	finished->state = RK_MPP_JOB_DONE;
	list_add_tail(&finished->session_link, &sessions[1]->active_jobs);
	sessions[1]->active_job_count = 1;

	INIT_LIST_HEAD(&batch.jobs);
	list_add_tail(&refused->link, &batch.jobs);
	list_add_tail(&poller->link, &batch.jobs);

	KUNIT_EXPECT_EQ(test, rk_mpp_execute_jobs(&batch), -ECANCELED);
	KUNIT_EXPECT_TRUE(test, list_empty(&sessions[1]->active_jobs));
	KUNIT_EXPECT_EQ(test, sessions[1]->active_job_count, 0U);
	KUNIT_EXPECT_EQ(test, refcount_read(&finished->refs), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->rejected_job_count), 1);
}

static void rk_mpp_rkvenc_slice_mode_kunit(struct kunit *test)
{
	struct rk_mpp_session session = {
		.client_type = RK_MPP_DEVICE_RKVENC,
	};
	u32 regs[RK_MPP_RKVENC_SLI_SPLIT_WORD + 1] = {};
	struct rk_mpp_job job = {
		.session = &session,
		.client_type = RK_MPP_DEVICE_RKVENC,
		.reg_builder.image = {
			.regs = regs,
			.reg_words = ARRAY_SIZE(regs),
		},
	};

	KUNIT_EXPECT_FALSE(test, rk_mpp_job_rkvenc_slice_mode(&job));

	regs[RK_MPP_RKVENC_ENC_PIC_WORD] = RK_MPP_RKVENC_ENC_PIC_SLEN_FIFO;
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_rkvenc_slice_mode(&job));

	regs[RK_MPP_RKVENC_SLI_SPLIT_WORD] = RK_MPP_RKVENC_SLI_SPLIT_EN;
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_rkvenc_slice_mode(&job));

	job.client_type = RK_MPP_DEVICE_RKVDEC;
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_rkvenc_slice_mode(&job));

	/*
	 * VEPU580 H.264 slice-flush erratum: the flush bit is cleared only
	 * when an external line buffer is programmed and the stream is H.264.
	 */
	job.client_type = RK_MPP_DEVICE_RKVENC;
	regs[RK_MPP_RKVENC_SLI_SPLIT_WORD] = RK_MPP_RKVENC_SLI_SPLIT_EN |
					     RK_MPP_RKVENC_SLI_SPLIT_FLUSH;

	/* No external line buffer: the register image is left untouched. */
	regs[RK_MPP_RKVENC_EXT_LINE_BUF_WORD] = 0;
	rk_mpp_job_rkvenc_fixup_slice_flush(&job);
	KUNIT_EXPECT_TRUE(test, regs[RK_MPP_RKVENC_SLI_SPLIT_WORD] &
			  RK_MPP_RKVENC_SLI_SPLIT_FLUSH);

	/* H.265 with an external line buffer is also untouched. */
	regs[RK_MPP_RKVENC_EXT_LINE_BUF_WORD] = 0x12340000;
	regs[RK_MPP_RKVENC_ENC_PIC_WORD] |= RK_MPP_RKVENC_ENC_PIC_STND;
	rk_mpp_job_rkvenc_fixup_slice_flush(&job);
	KUNIT_EXPECT_TRUE(test, regs[RK_MPP_RKVENC_SLI_SPLIT_WORD] &
			  RK_MPP_RKVENC_SLI_SPLIT_FLUSH);

	/* H.264 with an external line buffer loses the flush bit. */
	regs[RK_MPP_RKVENC_ENC_PIC_WORD] &= ~RK_MPP_RKVENC_ENC_PIC_STND;
	rk_mpp_job_rkvenc_fixup_slice_flush(&job);
	KUNIT_EXPECT_FALSE(test, regs[RK_MPP_RKVENC_SLI_SPLIT_WORD] &
			   RK_MPP_RKVENC_SLI_SPLIT_FLUSH);
	KUNIT_EXPECT_TRUE(test, regs[RK_MPP_RKVENC_SLI_SPLIT_WORD] &
			  RK_MPP_RKVENC_SLI_SPLIT_EN);
}

static void rk_mpp_rkvenc_slice_fifo_kunit(struct kunit *test)
{
	struct rk_mpp_job *full_job;
	struct rk_mpp_job *last_job;
	struct rk_mpp_hw *hw;
	u32 *regs;
	u32 value = 0;
	int i;

	full_job = kunit_kzalloc(test, sizeof(*full_job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, full_job);
	last_job = kunit_kzalloc(test, sizeof(*last_job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, last_job);

	spin_lock_init(&last_job->rkvenc_slice_lock);
	INIT_KFIFO(last_job->rkvenc_slice_fifo);

	KUNIT_EXPECT_FALSE(test, rk_mpp_job_rkvenc_slice_ready(last_job));
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_rkvenc_slice_done(last_job));
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_pop_rkvenc_slice(last_job, &value),
			-EAGAIN);

	rk_mpp_job_push_rkvenc_slice(last_job,
				     RK_MPP_RKVENC_SLICE_LAST | 0x1234);

	KUNIT_EXPECT_TRUE(test, rk_mpp_job_rkvenc_slice_ready(last_job));
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_rkvenc_slice_done(last_job));
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_pop_rkvenc_slice(last_job, &value), 0);
	KUNIT_EXPECT_EQ(test, value, RK_MPP_RKVENC_SLICE_LAST | 0x1234);
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_rkvenc_slice_ready(last_job));
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_rkvenc_slice_done(last_job));
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_pop_rkvenc_slice(last_job, &value),
			-ENODATA);

	spin_lock_init(&full_job->rkvenc_slice_lock);
	INIT_KFIFO(full_job->rkvenc_slice_fifo);

	/* Three records too many: the last slot stays free for the final one. */
	for (i = 0; i < RK_MPP_RKVENC_MAX_SLICE_FIFO + 2; i++)
		rk_mpp_job_push_rkvenc_slice(full_job, 0x100 + i);

	KUNIT_EXPECT_TRUE(test, rk_mpp_job_rkvenc_slice_ready(full_job));
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_rkvenc_slice_done(full_job));

	rk_mpp_job_push_rkvenc_slice(full_job, RK_MPP_RKVENC_SLICE_LAST | 5);
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_rkvenc_slice_done(full_job));
	/* A frame has one final record. */
	rk_mpp_job_push_rkvenc_slice(full_job, RK_MPP_RKVENC_SLICE_LAST);

	for (i = 0; i < RK_MPP_RKVENC_MAX_SLICE_FIFO - 1; i++) {
		KUNIT_EXPECT_EQ(test,
				rk_mpp_job_pop_rkvenc_slice(full_job, &value),
				0);
		KUNIT_EXPECT_EQ(test, value, 0x100U + i);
	}
	/* The final record carries the bytes of the three that did not fit. */
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_pop_rkvenc_slice(full_job, &value), 0);
	KUNIT_EXPECT_EQ(test, value,
			RK_MPP_RKVENC_SLICE_LAST |
			(3 * (0x100U + RK_MPP_RKVENC_MAX_SLICE_FIFO) + 5));
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_pop_rkvenc_slice(full_job, &value),
			-ENODATA);

	/* A frame that ends in an error still ends its slice stream. */
	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	regs = kunit_kzalloc(test, RK_MPP_RKVENC_SLICE_LEN_BASE + sizeof(u32),
			     GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	hw->regs[0] = (void __iomem *)regs;
	hw->reg_size[0] = RK_MPP_RKVENC_SLICE_LEN_BASE + sizeof(u32);
	last_job->rkvenc_slice_mode = true;
	last_job->rkvenc_slice_done = false;
	value = RK_MPP_RKVENC_INT_SLICE_DONE;
	KUNIT_EXPECT_FALSE(test, rk_mpp_rkvenc2_read_slice_len(hw, last_job,
							       &value));
	value = RK_MPP_RKVENC_INT_WATCHDOG;
	KUNIT_EXPECT_TRUE(test, rk_mpp_rkvenc2_read_slice_len(hw, last_job,
							      &value));
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_pop_rkvenc_slice(last_job, &value), 0);
	KUNIT_EXPECT_EQ(test, value, RK_MPP_RKVENC_SLICE_LAST);
}

static void rk_mpp_rkvenc_bs_overflow_kunit(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvenc2_advance_bs_write(0x1100, 0x2000,
							0x1000),
			0x1180U);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvenc2_advance_bs_write(0x1f80, 0x2000,
							0x1000),
			0x1000U);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvenc2_advance_bs_write(U32_MAX - 63,
						   U32_MAX, 0x1000),
			0x1000U);
	KUNIT_EXPECT_FALSE(test, rk_mpp_rkvenc2_irq_needs_reset(RK_MPP_RKVENC_INT_DONE));
	KUNIT_EXPECT_FALSE(test, rk_mpp_rkvenc2_irq_needs_reset(RK_MPP_RKVENC_INT_SLICE_DONE));
	KUNIT_EXPECT_TRUE(test, rk_mpp_rkvenc2_irq_needs_reset(RK_MPP_RKVENC_INT_BS_OVERFLOW));
	KUNIT_EXPECT_TRUE(test, rk_mpp_rkvenc2_irq_needs_reset(RK_MPP_RKVENC_INT_WATCHDOG));
	KUNIT_EXPECT_TRUE(test, rk_mpp_rkvenc2_irq_needs_reset(BIT(9)));
}

static void rk_mpp_rkvenc2_watchdog_threshold_kunit(struct kunit *test)
{
	u32 rsl_1920x1088 = (1920 / 8 - 1) |
			      ((1088 / 8 - 1) << 16);
	u32 rsl_1928x1088 = (1928 / 8 - 1) |
			      ((1088 / 8 - 1) << 16);
	u32 ticks_50ms = 50 * (800000000 / RK_MPP_RKVENC_WATCHDOG_SCALE_HZ);
	u32 ticks_100ms = 100 * (800000000 / RK_MPP_RKVENC_WATCHDOG_SCALE_HZ);
	u32 threshold;

	threshold = rk_mpp_rkvenc2_watchdog_threshold(0xab123456, rsl_1920x1088, 800000000);
	KUNIT_EXPECT_EQ(test, threshold, 0xab000000U | ticks_50ms);
	threshold = rk_mpp_rkvenc2_watchdog_threshold(0x00123456, rsl_1928x1088, 800000000);
	KUNIT_EXPECT_EQ(test, threshold, ticks_100ms);
	threshold = rk_mpp_rkvenc2_watchdog_threshold(0xcd000000, U32_MAX, U64_MAX);
	KUNIT_EXPECT_EQ(test, threshold, 0xcdffffffU);
}

static int rk_mpp_rkvenc2_dchs_patch_kunit_locked(struct rk_mpp_job *job)
{
	struct rk_mpp_service *srv = job->session->srv;
	int ret;

	mutex_lock(&srv->rkvenc_dchs_lifecycle_lock);
	ret = rk_mpp_rkvenc2_dchs_patch(job);
	mutex_unlock(&srv->rkvenc_dchs_lifecycle_lock);

	return ret;
}

static void
rk_mpp_rkvenc2_dchs_release_kunit_locked(struct rk_mpp_job *job)
{
	struct rk_mpp_service *srv = job->session->srv;

	mutex_lock(&srv->rkvenc_dchs_lifecycle_lock);
	rk_mpp_rkvenc2_dchs_release(job);
	mutex_unlock(&srv->rkvenc_dchs_lifecycle_lock);
}

static void rk_mpp_rkvenc2_dchs_remap_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session0;
	struct rk_mpp_session *session1;
	struct device_node *ccu_node;
	struct rk_mpp_hw *hw0;
	struct rk_mpp_hw *hw1;
	struct rk_mpp_hw *hw2;
	struct rk_mpp_job *producer;
	struct rk_mpp_job *consumer;
	struct rk_mpp_job *unrelated;
	u32 reg_words = RK_MPP_RKVENC_DCHS_WORD + 1;
	u32 producer_low;
	u32 consumer_low;
	u32 unrelated_low;
	u32 producer_patched;
	u32 consumer_patched;
	u32 unrelated_patched;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	session0 = kunit_kzalloc(test, sizeof(*session0), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session0);
	session1 = kunit_kzalloc(test, sizeof(*session1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session1);
	ccu_node = kunit_kzalloc(test, sizeof(*ccu_node), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_node);
	hw0 = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw0);
	hw1 = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw1);
	hw2 = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw2);
	producer = kunit_kzalloc(test, sizeof(*producer), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, producer);
	consumer = kunit_kzalloc(test, sizeof(*consumer), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, consumer);
	unrelated = kunit_kzalloc(test, sizeof(*unrelated), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, unrelated);
	rk_mpp_activation_init(producer);
	rk_mpp_activation_init(consumer);
	rk_mpp_activation_init(unrelated);

	mutex_init(&srv->rkvenc_dchs_lifecycle_lock);
	spin_lock_init(&srv->rkvenc_dchs_lock);
	session0->srv = srv;
	session0->client_type = RK_MPP_DEVICE_RKVENC;
	session0->id = 11;
	session1->srv = srv;
	session1->client_type = RK_MPP_DEVICE_RKVENC;
	session1->id = 12;

	hw0->ccu_node = ccu_node;
	hw0->core_id = 0;
	hw1->ccu_node = ccu_node;
	hw1->core_id = 1;
	hw2->ccu_node = ccu_node;
	hw2->core_id = 2;

	producer->session = session0;
	producer->client_type = RK_MPP_DEVICE_RKVENC;
	producer->current_activation->selected_hw = hw0;
	producer->id = 100;
	producer->reg_builder.image.reg_words = reg_words;
	producer->reg_builder.image.regs =
		kunit_kcalloc(test, reg_words, sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, producer->reg_builder.image.regs);
	producer->reg_builder.state = RK_MPP_REG_BUILDER_SEALED;

	consumer->session = session0;
	consumer->client_type = RK_MPP_DEVICE_RKVENC;
	consumer->current_activation->selected_hw = hw1;
	consumer->id = 101;
	consumer->reg_builder.image.reg_words = reg_words;
	consumer->reg_builder.image.regs =
		kunit_kcalloc(test, reg_words, sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, consumer->reg_builder.image.regs);
	consumer->reg_builder.state = RK_MPP_REG_BUILDER_SEALED;

	unrelated->session = session1;
	unrelated->client_type = RK_MPP_DEVICE_RKVENC;
	unrelated->current_activation->selected_hw = hw2;
	unrelated->id = 102;
	unrelated->reg_builder.image.reg_words = reg_words;
	unrelated->reg_builder.image.regs =
		kunit_kcalloc(test, reg_words, sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, unrelated->reg_builder.image.regs);
	unrelated->reg_builder.state = RK_MPP_REG_BUILDER_SEALED;

	producer_low = 2 << RK_MPP_RKVENC_DCHS_TXID_SHIFT;
	producer->reg_builder.image.regs[RK_MPP_RKVENC_DCHS_WORD] = producer_low;
	KUNIT_ASSERT_EQ(test,
			rk_mpp_rkvenc2_dchs_patch_kunit_locked(producer), 0);
	producer_patched =
		rk_mpp_job_resources(producer)->rkvenc_dchs_value;
	KUNIT_EXPECT_EQ(test,
			producer->reg_builder.image.regs[RK_MPP_RKVENC_DCHS_WORD],
			producer_low);
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_resources(producer)->rkvenc_dchs_active);
	KUNIT_EXPECT_PTR_EQ(test, srv->rkvenc_dchs[0].job, producer);
	KUNIT_EXPECT_EQ(test, srv->rkvenc_dchs[0].txid_orig, 2U);
	KUNIT_EXPECT_EQ(test, producer_patched & RK_MPP_RKVENC_DCHS_TXE,
			(u32)RK_MPP_RKVENC_DCHS_TXE);
	KUNIT_EXPECT_EQ(test, producer_patched & RK_MPP_RKVENC_DCHS_RXE, 0U);
	KUNIT_EXPECT_EQ(test, producer_patched & RK_MPP_RKVENC_DCHS_TXID_MASK,
			0U);
	KUNIT_EXPECT_EQ(test, producer_patched & RK_MPP_RKVENC_DCHS_RXID_MASK,
			0U);

	unrelated_low = (2 << RK_MPP_RKVENC_DCHS_RXID_SHIFT) |
			RK_MPP_RKVENC_DCHS_RXE;
	unrelated->reg_builder.image.regs[RK_MPP_RKVENC_DCHS_WORD] = unrelated_low;
	KUNIT_ASSERT_EQ(test,
			rk_mpp_rkvenc2_dchs_patch_kunit_locked(unrelated), 0);
	unrelated_patched =
		rk_mpp_job_resources(unrelated)->rkvenc_dchs_value;
	KUNIT_EXPECT_EQ(test,
			unrelated->reg_builder.image.regs[RK_MPP_RKVENC_DCHS_WORD],
			unrelated_low);
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_resources(unrelated)->rkvenc_dchs_active);
	KUNIT_EXPECT_PTR_EQ(test, srv->rkvenc_dchs[2].job, unrelated);
	KUNIT_EXPECT_EQ(test, unrelated_patched & RK_MPP_RKVENC_DCHS_RXE,
			0U);
	KUNIT_EXPECT_EQ(test, unrelated_patched & RK_MPP_RKVENC_DCHS_TXID_MASK,
			1U << RK_MPP_RKVENC_DCHS_TXID_SHIFT);
	KUNIT_EXPECT_EQ(test, unrelated_patched & RK_MPP_RKVENC_DCHS_RXID_MASK,
			0U);
	rk_mpp_rkvenc2_dchs_release_kunit_locked(unrelated);
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_resources(unrelated)->rkvenc_dchs_active);
	KUNIT_EXPECT_PTR_EQ(test, srv->rkvenc_dchs[2].job, NULL);

	consumer_low = (3 << RK_MPP_RKVENC_DCHS_TXID_SHIFT) |
		       (2 << RK_MPP_RKVENC_DCHS_RXID_SHIFT) |
		       RK_MPP_RKVENC_DCHS_RXE;
	consumer->reg_builder.image.regs[RK_MPP_RKVENC_DCHS_WORD] = consumer_low;
	KUNIT_ASSERT_EQ(test,
			rk_mpp_rkvenc2_dchs_patch_kunit_locked(consumer), 0);
	consumer_patched =
		rk_mpp_job_resources(consumer)->rkvenc_dchs_value;
	KUNIT_EXPECT_EQ(test,
			consumer->reg_builder.image.regs[RK_MPP_RKVENC_DCHS_WORD],
			consumer_low);
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_resources(consumer)->rkvenc_dchs_active);
	KUNIT_EXPECT_PTR_EQ(test, srv->rkvenc_dchs[1].job, consumer);
	KUNIT_EXPECT_EQ(test, consumer_patched & RK_MPP_RKVENC_DCHS_RXE,
			(u32)RK_MPP_RKVENC_DCHS_RXE);
	KUNIT_EXPECT_EQ(test, consumer_patched & RK_MPP_RKVENC_DCHS_TXID_MASK,
			1U << RK_MPP_RKVENC_DCHS_TXID_SHIFT);
	KUNIT_EXPECT_EQ(test, consumer_patched & RK_MPP_RKVENC_DCHS_RXID_MASK,
			0U << RK_MPP_RKVENC_DCHS_RXID_SHIFT);

	rk_mpp_rkvenc2_dchs_release_kunit_locked(consumer);
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_resources(consumer)->rkvenc_dchs_active);
	KUNIT_EXPECT_PTR_EQ(test, srv->rkvenc_dchs[1].job, NULL);

	rk_mpp_rkvenc2_dchs_release_kunit_locked(producer);
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_resources(producer)->rkvenc_dchs_active);
	KUNIT_EXPECT_PTR_EQ(test, srv->rkvenc_dchs[0].job, NULL);
}

static void rk_mpp_rkvenc2_dchs_independent_cores_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session;
	struct device_node *ccu_node;
	struct rk_mpp_hw *hws[RK_MPP_RKVENC_MAX_DCHS_CORES];
	struct rk_mpp_job *jobs[RK_MPP_RKVENC_MAX_DCHS_CORES];
	u32 reg_words = RK_MPP_RKVENC_DCHS_WORD + 1;
	u32 i;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	session = kunit_kzalloc(test, sizeof(*session), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	ccu_node = kunit_kzalloc(test, sizeof(*ccu_node), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_node);

	mutex_init(&srv->rkvenc_dchs_lifecycle_lock);
	spin_lock_init(&srv->rkvenc_dchs_lock);
	session->srv = srv;
	session->client_type = RK_MPP_DEVICE_RKVENC;
	session->id = 20;

	for (i = 0; i < ARRAY_SIZE(jobs); i++) {
		u32 patched;

		hws[i] = kunit_kzalloc(test, sizeof(*hws[i]), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, hws[i]);
		jobs[i] = kunit_kzalloc(test, sizeof(*jobs[i]), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, jobs[i]);
		rk_mpp_activation_init(jobs[i]);

		hws[i]->ccu_node = ccu_node;
		hws[i]->core_id = i;
		jobs[i]->session = session;
		jobs[i]->client_type = RK_MPP_DEVICE_RKVENC;
		jobs[i]->current_activation->selected_hw = hws[i];
		jobs[i]->id = 200 + i;
		jobs[i]->reg_builder.image.reg_words = reg_words;
		jobs[i]->reg_builder.image.regs =
			kunit_kcalloc(test, reg_words, sizeof(u32),
				      GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, jobs[i]->reg_builder.image.regs);
		jobs[i]->reg_builder.state = RK_MPP_REG_BUILDER_SEALED;

		jobs[i]->reg_builder.image.regs[RK_MPP_RKVENC_DCHS_WORD] =
			i << RK_MPP_RKVENC_DCHS_TXID_SHIFT;
		KUNIT_ASSERT_EQ(test,
				rk_mpp_rkvenc2_dchs_patch_kunit_locked(jobs[i]),
				0);
		patched = rk_mpp_job_resources(jobs[i])->rkvenc_dchs_value;
		KUNIT_EXPECT_EQ(test,
			jobs[i]->reg_builder.image.regs[
				RK_MPP_RKVENC_DCHS_WORD],
			i << RK_MPP_RKVENC_DCHS_TXID_SHIFT);

		KUNIT_EXPECT_TRUE(test, rk_mpp_job_resources(jobs[i])->rkvenc_dchs_active);
		KUNIT_EXPECT_PTR_EQ(test, srv->rkvenc_dchs[i].job, jobs[i]);
		KUNIT_EXPECT_EQ(test,
				patched & RK_MPP_RKVENC_DCHS_TXID_MASK,
				i << RK_MPP_RKVENC_DCHS_TXID_SHIFT);
		KUNIT_EXPECT_EQ(test,
				patched & RK_MPP_RKVENC_DCHS_RXE, 0U);
	}

	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvenc2_dchs_patch_kunit_locked(jobs[0]),
			-EBUSY);

	rk_mpp_rkvenc2_dchs_release_kunit_locked(jobs[0]);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_job_resources(jobs[0])->rkvenc_dchs_active);
	KUNIT_EXPECT_PTR_EQ(test, srv->rkvenc_dchs[0].job, NULL);
	srv->rkvenc_dchs[1].val |= RK_MPP_RKVENC_DCHS_RXE;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvenc2_dchs_patch_kunit_locked(jobs[0]),
			-ENOSPC);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_job_resources(jobs[0])->rkvenc_dchs_active);
	KUNIT_EXPECT_PTR_EQ(test, srv->rkvenc_dchs[0].job, NULL);

	for (i = 1; i < ARRAY_SIZE(jobs); i++) {
		rk_mpp_rkvenc2_dchs_release_kunit_locked(jobs[i]);
		KUNIT_EXPECT_FALSE(test, rk_mpp_job_resources(jobs[i])->rkvenc_dchs_active);
		KUNIT_EXPECT_PTR_EQ(test, srv->rkvenc_dchs[i].job, NULL);
	}
}

static void rk_mpp_rcb_invalid_index_kunit(struct kunit *test)
{
	struct rk_mpp_session session = {
		.client_type = RK_MPP_DEVICE_RKVENC,
	};
	struct rk_mpp_hw *hw;
	u32 max_words = RK_MPP_MAX_REG_IMAGE_BYTES / sizeof(u32);
	struct rk_mpp_job *job;

	mutex_init(&session.lock);

	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	hw->rcb_iova = 0x80000000;
	hw->rcb_size = 0x300;
	hw->rcb_count = 2;
	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_mpp_activation_init(job);

	job->session = &session;
	job->client_type = RK_MPP_DEVICE_RKVENC;
	job->current_activation->selected_hw = hw;
	hw->rcb_descs[0].index = 2;
	hw->rcb_descs[0].size = 0x100;
	hw->rcb_descs[1].index = 4;
	hw->rcb_descs[1].size = 0x100;
	job->reg_builder.image.rcb_count = 3;
	job->reg_builder.image.rcb_descs[0].index = 2;
	job->reg_builder.image.rcb_descs[0].size = 0x100;
	job->reg_builder.image.rcb_descs[1].index = max_words;
	job->reg_builder.image.rcb_descs[1].size = 0x100;
	job->reg_builder.image.rcb_descs[2].index = 4;
	job->reg_builder.image.rcb_descs[2].size = 0x100;

	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_rcb_info(job), 0);
	KUNIT_ASSERT_NOT_NULL(test, job->reg_builder.image.regs);
	KUNIT_ASSERT_GT(test, job->reg_builder.image.reg_words, 4U);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.regs[2], 0x80000000U);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.regs[4], 0x80000100U);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.kernel_binding_count, 2U);
	KUNIT_EXPECT_EQ(test, rk_mpp_job_hold_explicit_iova(job, 4), 0);
	job->reg_builder.image.regs[4]++;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_hold_explicit_iova(job, 4), -ERANGE);
	job->reg_builder.image.regs[4] = 0x80000100U;

	hw->rcb_iova = 0;
	job->reg_builder.image.rcb_count = 1;
	job->reg_builder.image.rcb_descs[0].index = 4;
	job->reg_builder.image.rcb_descs[0].size = 0x100;
	job->reg_builder.image.regs[4] = 0xdeadbeef;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_rcb_info(job), 0);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.regs[4], 0U);
	KUNIT_EXPECT_EQ(test, rk_mpp_job_hold_explicit_iova(job, 4), 0);

	/*
	 * An index past the client's own register region must be skipped like
	 * any other out-of-range descriptor, not fail the job: session-level
	 * rcb_descs are sticky, so returning an error here killed every later
	 * job on the session rather than just ignoring one bad entry.
	 */
	hw->rcb_iova = 0x80000000;
	job->reg_builder.image.rcb_count = 2;
	job->reg_builder.image.rcb_descs[0].index =
		RK_MPP_RKVENC2_MIN_REG_SIZE / sizeof(u32);
	job->reg_builder.image.rcb_descs[0].size = 0x100;
	job->reg_builder.image.rcb_descs[1].index = 4;
	job->reg_builder.image.rcb_descs[1].size = 0x100;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_rcb_info(job), 0);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.regs[4], 0x80000000U);

	/* A valid register number that is absent from trusted DT RCB data is not patched. */
	job->reg_builder.image.rcb_count = 2;
	job->reg_builder.image.rcb_descs[0].index = 3;
	job->reg_builder.image.rcb_descs[0].size = 0x80;
	job->reg_builder.image.rcb_descs[1].index = 4;
	job->reg_builder.image.rcb_descs[1].size = 0x100;
	job->reg_builder.image.regs[3] = 0xdeadbeef;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_rcb_info(job), 0);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.regs[3], 0xdeadbeefU);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.regs[4], 0x80000000U);

	/* A request cannot reserve more than the trusted descriptor permits. */
	job->reg_builder.image.rcb_count = 1;
	job->reg_builder.image.rcb_descs[0].index = 4;
	job->reg_builder.image.rcb_descs[0].size = 0x101;
	job->reg_builder.image.regs[4] = 0xa5a5a5a5;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_rcb_info(job), 0);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.regs[4], 0xa5a5a5a5U);

	kfree(job->reg_builder.image.regs);
}

static void rk_mpp_rcb_trusted_extent_kunit(struct kunit *test)
{
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *job;
	u32 *regs;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	regs = kunit_kcalloc(test, 8, sizeof(*regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	rk_mpp_activation_init(job);

	hw->rcb_iova = 0x80000000;
	hw->rcb_size = 0x200;
	hw->rcb_count = 2;
	job->client_type = RK_MPP_DEVICE_RKVENC;
	job->current_activation->selected_hw = hw;
	job->reg_builder.image.regs = regs;
	job->reg_builder.image.reg_words = 8;
	job->reg_builder.image.reg_bytes = 8 * sizeof(*regs);
	job->reg_builder.image.rcb_count = 3;

	hw->rcb_descs[0] = (struct rk_mpp_rcb_desc) {
		.index = 2,
		.size = 0x180,
	};
	hw->rcb_descs[1] = (struct rk_mpp_rcb_desc) {
		.index = 4,
		.size = 0x100,
	};
	job->reg_builder.image.rcb_descs[0] = (struct rk_mpp_rcb_desc) {
		.index = 2,
		.size = 1,
	};
	job->reg_builder.image.rcb_descs[1] = job->reg_builder.image.rcb_descs[0];
	job->reg_builder.image.rcb_descs[2] = (struct rk_mpp_rcb_desc) {
		.index = 4,
		.size = 1,
	};
	regs[4] = 0xa5a5a5a5;

	/* A short request still reserves the complete trusted hardware extent. */
	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_rcb_info(job), 0);
	KUNIT_EXPECT_EQ(test, regs[2], 0x80000000U);
	KUNIT_EXPECT_EQ(test, regs[4], 0xa5a5a5a5U);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.kernel_binding_count, 1U);

	/* With enough room, the duplicate is ignored and consumes no extent. */
	hw->rcb_size = 0x300;
	job->reg_builder.image.kernel_binding_count = 0;
	regs[2] = 0;
	regs[4] = 0;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_apply_rcb_info(job), 0);
	KUNIT_EXPECT_EQ(test, regs[2], 0x80000000U);
	KUNIT_EXPECT_EQ(test, regs[4], 0x80000180U);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.kernel_binding_count, 2U);
}

static void rk_mpp_rkvdec_rcb_width_gate_kunit(struct kunit *test)
{
	struct rk_mpp_session session = {
		.client_type = RK_MPP_DEVICE_RKVDEC,
	};
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *job;

	mutex_init(&session.lock);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	hw->rcb_min_width = 1920;
	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	job->session = &session;
	job->client_type = RK_MPP_DEVICE_RKVDEC;
	rk_mpp_activation_init(job);
	job->current_activation->selected_hw = hw;

	job->codec_info[RK_MPP_DEC_INFO_WIDTH].val = 1919;
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_rkvdec_rcb_enabled(job));

	job->codec_info[RK_MPP_DEC_INFO_WIDTH].val = 1920;
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_rkvdec_rcb_enabled(job));

	job->codec_info[RK_MPP_DEC_INFO_WIDTH].val = 0;
	hw->rcb_min_width = 0;
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_rkvdec_rcb_enabled(job));

	hw->rcb_min_width = 1920;
	job->client_type = RK_MPP_DEVICE_RKVENC;
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_rkvdec_rcb_enabled(job));
}

static void rk_mpp_switch_session_status_kunit(struct kunit *test)
{
	struct rk_mpp_session session = {};
	struct rk_mpp_session *active = &session;
	struct fd held_fd = {};
	struct mpp_bat_msg bat = {
		.fd = U32_MAX,
		.ret = 1234,
	};
	struct mpp_bat_msg out = {};
	struct rk_mpp_msg_v1 msg = {};
	void __user *user;
	unsigned long uncopied;
	bool skip_group = false;

	user = rk_mpp_kunit_user_payload(test, &bat, sizeof(bat));
	KUNIT_ASSERT_NOT_NULL(test, user);
	msg.data_ptr = (uintptr_t)user;
	msg.size = sizeof(bat);

	KUNIT_EXPECT_EQ(test,
			rk_mpp_switch_session(&active, &held_fd, &msg,
					      &skip_group), 0);
	KUNIT_EXPECT_PTR_EQ(test, active, &session);
	KUNIT_EXPECT_PTR_EQ(test, fd_file(held_fd), NULL);
	KUNIT_EXPECT_TRUE(test, skip_group);
	uncopied = copy_from_user(&out, user, sizeof(out));
	KUNIT_EXPECT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test, out.ret, -EBADF);
	KUNIT_EXPECT_EQ(test, out.fd, U32_MAX);
	KUNIT_EXPECT_EQ(test, out.flag, 0ULL);

	bat.flag = MPP_BAT_MSG_DONE;
	bat.fd = U32_MAX;
	bat.ret = 77;
	out = (struct mpp_bat_msg){};
	user = rk_mpp_kunit_user_payload(test, &bat, sizeof(bat));
	KUNIT_ASSERT_NOT_NULL(test, user);
	msg.data_ptr = (uintptr_t)user;
	skip_group = false;

	KUNIT_EXPECT_EQ(test,
			rk_mpp_switch_session(&active, &held_fd, &msg,
					      &skip_group), 0);
	KUNIT_EXPECT_PTR_EQ(test, active, &session);
	KUNIT_EXPECT_PTR_EQ(test, fd_file(held_fd), NULL);
	KUNIT_EXPECT_TRUE(test, skip_group);
	uncopied = copy_from_user(&out, user, sizeof(out));
	KUNIT_EXPECT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test, out.ret, 77);
	KUNIT_EXPECT_EQ(test, out.fd, U32_MAX);
	KUNIT_EXPECT_EQ(test, out.flag, (__u64)MPP_BAT_MSG_DONE);
}

static void rk_mpp_batch_server_wait_detect_kunit(struct kunit *test)
{
	struct {
		struct rk_mpp_msg_v1 reqs[4];
		struct mpp_bat_msg bat[2];
	} layout = {};
	void __user *user;
	unsigned long uncopied;
	uintptr_t base;

	user = rk_mpp_kunit_user_payload(test, &layout, sizeof(layout));
	KUNIT_ASSERT_NOT_NULL(test, user);
	base = (uintptr_t)user;

	layout.reqs[0].cmd = MPP_CMD_SET_SESSION_FD;
	layout.reqs[0].flags = MPP_FLAGS_MULTI_MSG;
	layout.reqs[0].size = sizeof(struct mpp_bat_msg);
	layout.reqs[0].data_ptr = base + sizeof(layout.reqs);
	layout.reqs[1].cmd = MPP_CMD_POLL_HW_FINISH;
	layout.reqs[1].flags = MPP_FLAGS_MULTI_MSG | MPP_FLAGS_LAST_MSG |
				MPP_FLAGS_POLL_NON_BLOCK;
	layout.reqs[2].cmd = MPP_CMD_SET_SESSION_FD;
	layout.reqs[2].flags = MPP_FLAGS_MULTI_MSG;
	layout.reqs[2].size = sizeof(struct mpp_bat_msg);
	layout.reqs[2].data_ptr = base + sizeof(layout.reqs) +
				   sizeof(layout.bat[0]);
	layout.reqs[3].cmd = MPP_CMD_POLL_HW_FINISH;
	layout.reqs[3].flags = MPP_FLAGS_MULTI_MSG | MPP_FLAGS_LAST_MSG |
				MPP_FLAGS_POLL_NON_BLOCK;
	uncopied = copy_to_user(user, &layout, sizeof(layout));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_is_batch_server_wait_ioctl(user,
							    &layout.reqs[0]));

	layout.reqs[2] = (struct rk_mpp_msg_v1){};
	uncopied = copy_to_user(user, &layout, sizeof(layout));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_is_batch_server_wait_ioctl(user,
							     &layout.reqs[0]));

	layout.reqs[0].data_ptr = base +
		(RK_MPP_MAX_BATCH_WAIT_MSGS + 2) * sizeof(struct rk_mpp_msg_v1);
	uncopied = copy_to_user(user, &layout, sizeof(layout));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_is_batch_server_wait_ioctl(user,
							     &layout.reqs[0]));
}

static void rk_mpp_batch_server_wait_collect_reject_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session session = {};
	struct {
		struct rk_mpp_msg_v1 reqs[2];
		struct mpp_bat_msg bat[1];
	} layout = {};
	struct mpp_bat_msg out = {};
	void __user *user;
	unsigned long uncopied;
	uintptr_t base;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	session.srv = srv;

	user = rk_mpp_kunit_user_payload(test, &layout, sizeof(layout));
	KUNIT_ASSERT_NOT_NULL(test, user);
	base = (uintptr_t)user;

	layout.reqs[0].cmd = MPP_CMD_SET_SESSION_FD;
	layout.reqs[0].flags = MPP_FLAGS_MULTI_MSG;
	layout.reqs[0].size = sizeof(struct mpp_bat_msg);
	layout.reqs[0].data_ptr = base + sizeof(layout.reqs);
	layout.reqs[1].cmd = MPP_CMD_POLL_HW_FINISH;
	layout.reqs[1].flags = MPP_FLAGS_MULTI_MSG | MPP_FLAGS_LAST_MSG |
				MPP_FLAGS_POLL_NON_BLOCK;
	layout.bat[0].fd = U32_MAX;
	layout.bat[0].ret = 123;
	uncopied = copy_to_user(user, &layout, sizeof(layout));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	KUNIT_EXPECT_EQ(test,
			rk_mpp_collect_msgs(&session, MPP_IOC_CFG_V1, user),
			-EOPNOTSUPP);

	uncopied = copy_from_user(&out, (u8 __user *)user +
				  sizeof(layout.reqs), sizeof(out));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	KUNIT_EXPECT_EQ(test, out.ret, 123);
	KUNIT_EXPECT_EQ(test, out.fd, U32_MAX);
}

static void rk_mpp_collect_msg_limit_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session session = {};
	struct {
		struct rk_mpp_msg_v1 reqs[RK_MPP_MAX_BATCH_MSGS + 1];
		struct mpp_bat_msg bat;
	} *layout;
	void __user *user;
	uintptr_t bat_user;
	u32 i;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	session.srv = srv;
	layout = kunit_kzalloc(test, sizeof(*layout), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, layout);
	layout->bat.flag = MPP_BAT_MSG_DONE;
	layout->bat.fd = U32_MAX;

	user = rk_mpp_kunit_user_payload(test, layout, sizeof(*layout));
	KUNIT_ASSERT_NOT_NULL(test, user);
	bat_user = (uintptr_t)((u8 __user *)user + offsetof(typeof(*layout), bat));
	for (i = 0; i < ARRAY_SIZE(layout->reqs); i++) {
		layout->reqs[i].cmd = MPP_CMD_SET_SESSION_FD;
		layout->reqs[i].flags = MPP_FLAGS_MULTI_MSG;
		layout->reqs[i].size = sizeof(layout->bat);
		layout->reqs[i].data_ptr = bat_user;
	}
	KUNIT_ASSERT_EQ(test, copy_to_user(user, layout, sizeof(*layout)), 0UL);

	KUNIT_EXPECT_EQ(test,
			rk_mpp_collect_msgs(&session, MPP_IOC_CFG_V1, user),
			-EINVAL);
}

static void rk_mpp_batch_session_switch_split_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session0;
	struct rk_mpp_session *session1;
	struct rk_mpp_batch_state *batch;
	struct rk_mpp_job *job0;
	struct rk_mpp_job *job0_again;
	struct rk_mpp_job *job0_second;
	struct rk_mpp_job *job1;
	struct rk_mpp_job *iter;
	int ret;

	/* Job release proves the dispatch lease under the service lock. */
	srv = rk_mpp_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	session0 = kunit_kzalloc(test, sizeof(*session0), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session0);
	session1 = kunit_kzalloc(test, sizeof(*session1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session1);
	batch = kunit_kzalloc(test, sizeof(*batch), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, batch);
	INIT_LIST_HEAD(&batch->jobs);
	ret = kunit_add_action_or_reset(test, rk_mpp_kunit_batch_release,
					batch);
	KUNIT_ASSERT_EQ(test, ret, 0);
	session0->srv = srv;
	session1->srv = srv;
	mutex_init(&session0->lock);
	mutex_init(&session1->lock);
	refcount_set(&session0->refs, 1);
	refcount_set(&session1->refs, 1);

	job0 = rk_mpp_batch_get_job(batch, session0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(job0));
	job0_again = rk_mpp_batch_get_job(batch, session0);
	KUNIT_EXPECT_PTR_EQ(test, job0_again, job0);
	KUNIT_EXPECT_TRUE(test, list_is_singular(&batch->jobs));
	KUNIT_EXPECT_EQ(test, refcount_read(&session0->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&session1->refs), 1);

	batch->cur_job = NULL;
	job1 = rk_mpp_batch_get_job(batch, session1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(job1));
	KUNIT_EXPECT_PTR_NE(test, job1, job0);
	KUNIT_EXPECT_EQ(test, refcount_read(&session0->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&session1->refs), 2);

	batch->cur_job = NULL;
	job0_second = rk_mpp_batch_get_job(batch, session0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(job0_second));
	KUNIT_EXPECT_PTR_NE(test, job0_second, job0);
	KUNIT_EXPECT_PTR_NE(test, job0_second, job1);
	KUNIT_EXPECT_EQ(test, refcount_read(&session0->refs), 3);
	KUNIT_EXPECT_EQ(test, refcount_read(&session1->refs), 2);

	iter = list_first_entry(&batch->jobs, struct rk_mpp_job, link);
	KUNIT_EXPECT_PTR_EQ(test, iter, job0);
	iter = list_next_entry(iter, link);
	KUNIT_EXPECT_PTR_EQ(test, iter, job1);
	iter = list_next_entry(iter, link);
	KUNIT_EXPECT_PTR_EQ(test, iter, job0_second);
	KUNIT_EXPECT_TRUE(test, list_is_last(&iter->link, &batch->jobs));

	kunit_release_action(test, rk_mpp_kunit_batch_release, batch);
	KUNIT_EXPECT_TRUE(test, list_empty(&batch->jobs));
	KUNIT_EXPECT_PTR_EQ(test, batch->cur_job, NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&session0->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&session1->refs), 1);
}

static void rk_mpp_batch_session_snapshot_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session;
	struct rk_mpp_batch_state *batch;
	struct rk_mpp_job *job0;
	struct rk_mpp_job *job1;
	int ret;

	/* Job release proves the dispatch lease under the service lock. */
	srv = rk_mpp_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	session = kunit_kzalloc(test, sizeof(*session), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	batch = kunit_kzalloc(test, sizeof(*batch), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, batch);
	session->srv = srv;
	session->client_type = RK_MPP_DEVICE_RKVDEC;
	session->initialized = true;
	session->state_seq = 7;
	session->trans_count = 2;
	session->rcb_count = 1;
	mutex_init(&session->lock);
	refcount_set(&session->refs, 1);
	session->trans_table[0] = 17;
	session->trans_table[1] = 29;
	session->rcb_descs[0].index = 4;
	session->rcb_descs[0].size = 0x100;
	session->codec_info[RK_MPP_DEC_INFO_WIDTH].val = 1920;
	INIT_LIST_HEAD(&batch->jobs);
	ret = kunit_add_action_or_reset(test, rk_mpp_kunit_batch_release,
					batch);
	KUNIT_ASSERT_EQ(test, ret, 0);

	job0 = rk_mpp_batch_get_job(batch, session);
	KUNIT_ASSERT_FALSE(test, IS_ERR(job0));
	KUNIT_EXPECT_TRUE(test, job0->session_initialized);
	KUNIT_EXPECT_EQ(test, job0->session_seq, 7ULL);
	KUNIT_EXPECT_EQ(test, job0->client_type,
			(enum rk_mpp_device_type)RK_MPP_DEVICE_RKVDEC);
	KUNIT_EXPECT_EQ(test, job0->trans_count, 2U);
	KUNIT_EXPECT_EQ(test, job0->trans_table[0], (u16)17);
	KUNIT_EXPECT_EQ(test, job0->trans_table[1], (u16)29);
	KUNIT_EXPECT_EQ(test, job0->reg_builder.image.rcb_count, 1U);
	KUNIT_EXPECT_EQ(test, job0->reg_builder.image.rcb_descs[0].index, 4U);
	KUNIT_EXPECT_EQ(test,
			job0->codec_info[RK_MPP_DEC_INFO_WIDTH].val, 1920ULL);

	session->state_seq = 8;
	session->trans_table[0] = 31;
	session->codec_info[RK_MPP_DEC_INFO_WIDTH].val = 3840;
	batch->cur_job = NULL;
	job1 = rk_mpp_batch_get_job(batch, session);
	KUNIT_ASSERT_FALSE(test, IS_ERR(job1));
	KUNIT_EXPECT_EQ(test, job0->session_seq, 7ULL);
	KUNIT_EXPECT_EQ(test, job0->trans_table[0], (u16)17);
	KUNIT_EXPECT_EQ(test,
			job0->codec_info[RK_MPP_DEC_INFO_WIDTH].val, 1920ULL);
	KUNIT_EXPECT_EQ(test, job1->session_seq, 8ULL);
	KUNIT_EXPECT_EQ(test, job1->trans_table[0], (u16)31);
	KUNIT_EXPECT_EQ(test,
			job1->codec_info[RK_MPP_DEC_INFO_WIDTH].val, 3840ULL);

	kunit_release_action(test, rk_mpp_kunit_batch_release, batch);
	KUNIT_EXPECT_EQ(test, refcount_read(&session->refs), 1);
}

static void rk_mpp_reset_session_staged_cancel_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session0;
	struct rk_mpp_session *session1;
	struct rk_mpp_batch_state *batch;
	struct mpp_request req = {
		.cmd = MPP_CMD_RESET_SESSION,
	};
	struct rk_mpp_job *job0;
	struct rk_mpp_job *job1;
	struct rk_mpp_job *job0_second;
	struct rk_mpp_job *new_job0;
	int ret;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	session0 = kunit_kzalloc(test, sizeof(*session0), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session0);
	session1 = kunit_kzalloc(test, sizeof(*session1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session1);
	batch = kunit_kzalloc(test, sizeof(*batch), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, batch);
	session0->srv = srv;
	session0->client_type = RK_MPP_DEVICE_RKVDEC;
	session0->initialized = true;
	session0->state_seq = 10;
	session1->srv = srv;
	session1->client_type = RK_MPP_DEVICE_RKVENC;
	session1->initialized = true;
	mutex_init(&srv->sched_lock);
	INIT_LIST_HEAD(&srv->queued_jobs);
	mutex_init(&session0->lock);
	mutex_init(&session0->explicit_map_lock);
	mutex_init(&session1->lock);
	mutex_init(&session1->explicit_map_lock);
	INIT_LIST_HEAD(&session0->imports);
	INIT_LIST_HEAD(&session1->imports);
	INIT_LIST_HEAD(&session0->active_jobs);
	INIT_LIST_HEAD(&session1->active_jobs);
	init_waitqueue_head(&session0->wait);
	init_waitqueue_head(&session1->wait);
	refcount_set(&session0->refs, 1);
	refcount_set(&session1->refs, 1);
	INIT_LIST_HEAD(&batch->jobs);
	ret = kunit_add_action_or_reset(test, rk_mpp_kunit_batch_release,
					batch);
	KUNIT_ASSERT_EQ(test, ret, 0);

	job0 = rk_mpp_batch_get_job(batch, session0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(job0));
	batch->cur_job = NULL;
	job1 = rk_mpp_batch_get_job(batch, session1);
	KUNIT_ASSERT_FALSE(test, IS_ERR(job1));
	batch->cur_job = NULL;
	job0_second = rk_mpp_batch_get_job(batch, session0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(job0_second));

	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(session0, &req, batch),
			0);
	KUNIT_EXPECT_EQ(test, session0->state_seq, 11ULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&session0->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&session1->refs), 2);
	KUNIT_EXPECT_PTR_EQ(test, batch->cur_job, NULL);
	KUNIT_EXPECT_TRUE(test, list_is_singular(&batch->jobs));
	KUNIT_EXPECT_PTR_EQ(test,
			    list_first_entry(&batch->jobs,
					     struct rk_mpp_job, link),
			    job1);

	new_job0 = rk_mpp_batch_get_job(batch, session0);
	KUNIT_ASSERT_FALSE(test, IS_ERR(new_job0));
	KUNIT_EXPECT_EQ(test, new_job0->session_seq, 11ULL);
	kunit_release_action(test, rk_mpp_kunit_batch_release, batch);
	KUNIT_EXPECT_EQ(test, refcount_read(&session0->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&session1->refs), 1);
}

static void rk_mpp_session_reinit_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session session = {
		.client_type = RK_MPP_DEVICE_BUTT,
	};
	struct rk_mpp_batch_state batch = {};
	struct mpp_request req = {
		.cmd = MPP_CMD_INIT_CLIENT_TYPE,
		.size = sizeof(u32),
	};
	struct rk_mpp_job *sentinel = (struct rk_mpp_job *)0x1;
	u32 client_type = RK_MPP_DEVICE_RKVDEC;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	srv->hw_support = BIT(RK_MPP_DEVICE_RKVDEC) |
			  BIT(RK_MPP_DEVICE_RKVENC);
	session.srv = srv;
	mutex_init(&srv->hw_lock);
	mutex_init(&session.lock);
	req.data = rk_mpp_kunit_user_payload(test, &client_type,
					     sizeof(client_type));
	KUNIT_ASSERT_NOT_NULL(test, req.data);

	batch.cur_job = sentinel;
	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(&session, &req, &batch), 0);
	KUNIT_EXPECT_TRUE(test, session.initialized);
	KUNIT_EXPECT_EQ(test, session.client_type,
			(enum rk_mpp_device_type)RK_MPP_DEVICE_RKVDEC);
	KUNIT_EXPECT_PTR_EQ(test, batch.cur_job, NULL);

	batch.cur_job = sentinel;
	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(&session, &req, &batch), 0);
	KUNIT_EXPECT_PTR_EQ(test, batch.cur_job, NULL);

	client_type = RK_MPP_DEVICE_RKVENC;
	KUNIT_ASSERT_EQ(test, copy_to_user(req.data, &client_type,
					   sizeof(client_type)), 0UL);
	batch.cur_job = sentinel;
	KUNIT_EXPECT_EQ(test, rk_mpp_process_request(&session, &req, &batch),
			-EBUSY);
	KUNIT_EXPECT_EQ(test, session.client_type,
			(enum rk_mpp_device_type)RK_MPP_DEVICE_RKVDEC);
	KUNIT_EXPECT_PTR_EQ(test, batch.cur_job, sentinel);
}

static void rk_mpp_job_queue_current_kunit(struct kunit *test)
{
	struct rk_mpp_hw_match *match;
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session;
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *job;

	match = kunit_kzalloc(test, sizeof(*match), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, match);
	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	session = kunit_kzalloc(test, sizeof(*session), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_mpp_activation_init(job);

	match->type = RK_MPP_DEVICE_RKVDEC;
	match->contributes_support = true;
	session->srv = srv;
	session->state_seq = 7;
	hw->match = match;
	hw->core_id = 0;
	job->session = session;
	job->current_activation->selected_hw = hw;
	job->session_seq = 6;
	job->client_type = RK_MPP_DEVICE_RKVDEC;
	job->session_initialized = true;

	mutex_init(&srv->sched_lock);
	INIT_LIST_HEAD(&srv->queued_jobs);
	mutex_init(&session->lock);
	INIT_LIST_HEAD(&session->active_jobs);
	INIT_LIST_HEAD(&job->session_link);
	INIT_LIST_HEAD(&job->sched_link);
	INIT_LIST_HEAD(&job->abort_link);
	refcount_set(&job->refs, 1);

	KUNIT_EXPECT_EQ(test, rk_mpp_job_queue_current_locked(job),
			-ECANCELED);
	KUNIT_EXPECT_TRUE(test, list_empty(&session->active_jobs));
	KUNIT_EXPECT_TRUE(test, list_empty(&srv->queued_jobs));
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);

	job->session_seq = session->state_seq;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_queue_current_locked(job), 0);
	KUNIT_EXPECT_FALSE(test, list_empty(&session->active_jobs));
	KUNIT_EXPECT_FALSE(test, list_empty(&srv->queued_jobs));
	KUNIT_EXPECT_EQ(test, session->active_job_count, 1U);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->queued_job_count), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&hw->queued_job_count), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 3);

	list_del_init(&job->session_link);
	list_del_init(&job->sched_link);
}

static void rk_mpp_job_hw_pin_kunit(struct kunit *test)
{
	struct rk_mpp_session session = {};
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *job;
	struct rk_mpp_hw *pinned;
	bool released;

	mutex_init(&session.lock);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	refcount_set(&hw->refs, 1);
	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	job->session = &session;
	rk_mpp_activation_init(job);
	job->current_activation->selected_hw = hw;

	pinned = rk_mpp_job_get_hw(job);
	KUNIT_ASSERT_PTR_EQ(test, pinned, hw);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 2);

	released = rk_mpp_activation_release_selected_hw(job->current_activation);
	KUNIT_ASSERT_TRUE(test, released);
	KUNIT_EXPECT_PTR_EQ(test, job->current_activation->selected_hw, NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);
	KUNIT_EXPECT_FALSE(test, completion_done(&hw->released));
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_job_get_hw(job), NULL);

	rk_mpp_hw_put(pinned);
	KUNIT_EXPECT_TRUE(test, completion_done(&hw->released));
}

static void rk_mpp_import_cache_identity_kunit(struct kunit *test)
{
	struct rk_mpp_import_cache_fixture {
		struct rk_mpp_session session;
		struct device dev0;
		struct device dev1;
		struct dma_buf dmabuf0;
		struct dma_buf dmabuf1;
		struct dma_buf dmabuf2;
		struct rk_mpp_import import0;
		struct rk_mpp_import import1;
		struct rk_mpp_import import2;
		struct rk_mpp_import import3;
		struct rk_mpp_import import4;
	} *fixture;
	struct rk_mpp_import *found;
	LIST_HEAD(stale_imports);

	fixture = kunit_kzalloc(test, sizeof(*fixture), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fixture);
	INIT_LIST_HEAD(&fixture->session.imports);

	fixture->import0.fd = 7;
	fixture->import0.dev = &fixture->dev0;
	fixture->import0.dmabuf = &fixture->dmabuf0;
	refcount_set(&fixture->import0.refs, 2);
	fixture->import1.fd = 7;
	fixture->import1.dev = &fixture->dev0;
	fixture->import1.dmabuf = &fixture->dmabuf1;
	fixture->import2.fd = 7;
	fixture->import2.dev = &fixture->dev1;
	fixture->import2.dmabuf = &fixture->dmabuf1;
	fixture->import3.fd = 8;
	fixture->import3.dev = &fixture->dev0;
	fixture->import3.dmabuf = &fixture->dmabuf1;
	fixture->import4.fd = 7;
	fixture->import4.dev = &fixture->dev1;
	fixture->import4.dmabuf = &fixture->dmabuf0;
	refcount_set(&fixture->import4.refs, 2);
	INIT_LIST_HEAD(&fixture->import0.link);
	INIT_LIST_HEAD(&fixture->import1.link);
	INIT_LIST_HEAD(&fixture->import2.link);
	INIT_LIST_HEAD(&fixture->import3.link);
	INIT_LIST_HEAD(&fixture->import4.link);
	list_add_tail(&fixture->import0.link, &fixture->session.imports);
	list_add_tail(&fixture->import1.link, &fixture->session.imports);
	list_add_tail(&fixture->import2.link, &fixture->session.imports);
	list_add_tail(&fixture->import3.link, &fixture->session.imports);
	list_add_tail(&fixture->import4.link, &fixture->session.imports);

	found = rk_mpp_find_import_locked(&fixture->session, 7,
					  &fixture->dev0, &fixture->dmabuf0);
	KUNIT_EXPECT_PTR_EQ(test, found, &fixture->import0);
	found = rk_mpp_find_import_locked(&fixture->session, 7,
					  &fixture->dev0, &fixture->dmabuf1);
	KUNIT_EXPECT_PTR_EQ(test, found, &fixture->import1);
	found = rk_mpp_find_import_locked(&fixture->session, 7,
					  &fixture->dev0, &fixture->dmabuf2);
	KUNIT_EXPECT_PTR_EQ(test, found, NULL);

	rk_mpp_collect_stale_imports_locked(&fixture->session, 7,
					    &fixture->dmabuf1,
					    &stale_imports);
	KUNIT_EXPECT_FALSE(test, list_is_singular(&stale_imports));
	found = list_first_entry(&stale_imports, struct rk_mpp_import, link);
	KUNIT_EXPECT_PTR_EQ(test, found, &fixture->import0);
	found = list_next_entry(found, link);
	KUNIT_EXPECT_PTR_EQ(test, found, &fixture->import4);
	KUNIT_EXPECT_TRUE(test, list_is_last(&found->link, &stale_imports));
	KUNIT_EXPECT_FALSE(test, list_empty(&fixture->import1.link));
	KUNIT_EXPECT_FALSE(test, list_empty(&fixture->import2.link));
	KUNIT_EXPECT_FALSE(test, list_empty(&fixture->import3.link));
	rk_mpp_import_list_put(&stale_imports);
	KUNIT_EXPECT_TRUE(test, list_empty(&stale_imports));
	KUNIT_EXPECT_EQ(test, refcount_read(&fixture->import0.refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&fixture->import4.refs), 1);
}

static void rk_mpp_release_fd_all_devices_kunit(struct kunit *test)
{
	struct rk_mpp_session session = {};
	struct device *dev0;
	struct device *dev1;
	struct rk_mpp_import *fd0_dev0;
	struct rk_mpp_import *fd0_dev1;
	struct rk_mpp_import *fd1_dev0;
	struct rk_mpp_import *iter;
	unsigned int remaining = 0;

	mutex_init(&session.lock);
	mutex_init(&session.explicit_map_lock);
	INIT_LIST_HEAD(&session.imports);

	dev0 = kunit_kzalloc(test, sizeof(*dev0), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev0);
	dev1 = kunit_kzalloc(test, sizeof(*dev1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev1);
	device_initialize(dev0);
	dev0->release = rk_mpp_kunit_device_release;
	device_initialize(dev1);
	dev1->release = rk_mpp_kunit_device_release;
	session.explicit_map_dev = get_device(dev0);

	fd0_dev0 = kunit_kzalloc(test, sizeof(*fd0_dev0), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fd0_dev0);
	fd0_dev0->fd = 7;
	fd0_dev0->dev = dev0;
	refcount_set(&fd0_dev0->refs, 2);
	INIT_LIST_HEAD(&fd0_dev0->link);
	list_add_tail(&fd0_dev0->link, &session.imports);

	fd0_dev1 = kunit_kzalloc(test, sizeof(*fd0_dev1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fd0_dev1);
	fd0_dev1->fd = 7;
	fd0_dev1->dev = dev1;
	refcount_set(&fd0_dev1->refs, 2);
	INIT_LIST_HEAD(&fd0_dev1->link);
	list_add_tail(&fd0_dev1->link, &session.imports);

	fd1_dev0 = kunit_kzalloc(test, sizeof(*fd1_dev0), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fd1_dev0);
	fd1_dev0->fd = 8;
	fd1_dev0->dev = dev0;
	refcount_set(&fd1_dev0->refs, 2);
	INIT_LIST_HEAD(&fd1_dev0->link);
	list_add_tail(&fd1_dev0->link, &session.imports);

	KUNIT_EXPECT_EQ(test, rk_mpp_release_fd(&session, 7), 0);
	KUNIT_EXPECT_TRUE(test, list_empty(&fd0_dev0->link));
	KUNIT_EXPECT_TRUE(test, list_empty(&fd0_dev1->link));
	KUNIT_EXPECT_FALSE(test, list_empty(&fd1_dev0->link));
	KUNIT_EXPECT_EQ(test, refcount_read(&fd0_dev0->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&fd0_dev1->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&fd1_dev0->refs), 2);
	KUNIT_EXPECT_PTR_EQ(test, session.explicit_map_dev, dev0);

	list_for_each_entry(iter, &session.imports, link) {
		remaining++;
		KUNIT_EXPECT_EQ(test, iter->fd, 8);
		KUNIT_EXPECT_PTR_EQ(test, iter->dev, dev0);
	}
	KUNIT_EXPECT_EQ(test, remaining, 1U);

	KUNIT_EXPECT_EQ(test, rk_mpp_release_fd(&session, 7), -EINVAL);
	KUNIT_EXPECT_EQ(test, rk_mpp_release_fd(&session, 99), -EINVAL);
	KUNIT_EXPECT_FALSE(test, list_empty(&fd1_dev0->link));

	KUNIT_EXPECT_EQ(test, rk_mpp_release_fd(&session, 8), 0);
	KUNIT_EXPECT_TRUE(test, list_empty(&fd1_dev0->link));
	KUNIT_EXPECT_EQ(test, refcount_read(&fd1_dev0->refs), 1);
	KUNIT_EXPECT_PTR_EQ(test, session.explicit_map_dev, NULL);

	put_device(dev1);
	put_device(dev0);
}

static void rk_mpp_session_poll_nonblock_pending_kunit(struct kunit *test)
{
	struct rk_mpp_session session = {
		.active_job_count = 1,
	};
	struct mpp_request req = {
		.cmd = MPP_CMD_POLL_HW_IRQ,
	};
	struct rk_mpp_job *job;
	u32 value;

	mutex_init(&session.lock);
	INIT_LIST_HEAD(&session.active_jobs);
	init_waitqueue_head(&session.wait);

	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);

	job->session = &session;
	job->state = RK_MPP_JOB_ACTIVE;
	job->result = -EINPROGRESS;
	refcount_set(&job->refs, 1);
	INIT_LIST_HEAD(&job->session_link);
	list_add_tail(&job->session_link, &session.active_jobs);

	KUNIT_EXPECT_EQ(test,
			rk_mpp_session_poll_job(&session,
						MPP_FLAGS_POLL_NON_BLOCK),
			-EAGAIN);
	KUNIT_EXPECT_FALSE(test, list_empty(&session.active_jobs));
	KUNIT_EXPECT_EQ(test, session.active_job_count, 1U);
	KUNIT_EXPECT_EQ(test, job->state,
			(enum rk_mpp_job_state)RK_MPP_JOB_ACTIVE);
	KUNIT_EXPECT_EQ(test, job->result, -EINPROGRESS);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);

	/* Empty-buffer nonblocking slice poll deliberately drains and discards. */
	job->rkvenc_slice_mode = true;
	spin_lock_init(&job->rkvenc_slice_lock);
	INIT_KFIFO(job->rkvenc_slice_fifo);
	rk_mpp_job_push_rkvenc_slice(job, 0x1234);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_session_poll_irq(&session, &req,
						MPP_FLAGS_POLL_NON_BLOCK),
			-EAGAIN);
	KUNIT_EXPECT_EQ(test, rk_mpp_job_pop_rkvenc_slice(job, &value),
			-EAGAIN);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);

	list_del_init(&job->session_link);
}

struct rk_mpp_kunit_poll_slice_buf {
	struct rk_mpp_rkvenc_poll_slice_cfg cfg;
	u32 slice_info[4];
};

static void rk_mpp_session_poll_irq_nonblock_last_kunit(struct kunit *test)
{
	struct rk_mpp_session session = {
		.active_job_count = 1,
	};
	struct mpp_request req = {
		.cmd = MPP_CMD_POLL_HW_IRQ,
		.size = sizeof(struct rk_mpp_kunit_poll_slice_buf),
	};
	struct rk_mpp_kunit_poll_slice_buf *buf;
	struct rk_mpp_job *job;

	mutex_init(&session.lock);
	INIT_LIST_HEAD(&session.active_jobs);
	init_waitqueue_head(&session.wait);

	buf = kunit_kzalloc(test, sizeof(*buf), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	buf->cfg.count_max = ARRAY_SIZE(buf->slice_info);
	req.data = rk_mpp_kunit_user_payload(test, buf, sizeof(*buf));
	KUNIT_ASSERT_NOT_NULL(test, req.data);

	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);

	job->session = &session;
	job->state = RK_MPP_JOB_ACTIVE;
	job->result = -EINPROGRESS;
	job->rkvenc_slice_mode = true;
	/* The completion poll copies readback from the sealed image. */
	job->reg_builder.state = RK_MPP_REG_BUILDER_SEALED;
	refcount_set(&job->refs, 2);
	spin_lock_init(&job->rkvenc_slice_lock);
	INIT_KFIFO(job->rkvenc_slice_fifo);
	INIT_LIST_HEAD(&job->session_link);
	list_add_tail(&job->session_link, &session.active_jobs);

	/*
	 * The final record is queued before the job completes.  A buffered
	 * nonblocking poll returns what precedes it and leaves it queued...
	 */
	rk_mpp_job_push_rkvenc_slice(job, 0x100);
	rk_mpp_job_push_rkvenc_slice(job, RK_MPP_RKVENC_SLICE_LAST | 0x200);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_session_poll_irq(&session, &req,
						MPP_FLAGS_POLL_NON_BLOCK), 0);
	KUNIT_ASSERT_EQ(test, copy_from_user(buf, req.data, sizeof(*buf)),
			0UL);
	KUNIT_EXPECT_EQ(test, buf->cfg.count_ret, 1);
	KUNIT_EXPECT_EQ(test, buf->slice_info[0], 0x100U);
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_rkvenc_slice_ready(job));

	/* ...and -EAGAIN means that nothing at all was handed over. */
	memset(buf, 0, sizeof(*buf));
	buf->cfg.count_max = ARRAY_SIZE(buf->slice_info);
	KUNIT_ASSERT_EQ(test, copy_to_user(req.data, buf, sizeof(*buf)), 0UL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_session_poll_irq(&session, &req,
						MPP_FLAGS_POLL_NON_BLOCK),
			-EAGAIN);
	KUNIT_ASSERT_EQ(test, copy_from_user(buf, req.data, sizeof(*buf)),
			0UL);
	KUNIT_EXPECT_EQ(test, buf->cfg.count_ret, 0);
	KUNIT_EXPECT_EQ(test, buf->slice_info[0], 0U);
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_rkvenc_slice_ready(job));
	KUNIT_EXPECT_FALSE(test, list_empty(&session.active_jobs));
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 2);

	/* The final record arrives with the completion it announces. */
	job->state = RK_MPP_JOB_DONE;
	job->result = 0;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_session_poll_irq(&session, &req,
						MPP_FLAGS_POLL_NON_BLOCK), 0);
	KUNIT_ASSERT_EQ(test, copy_from_user(buf, req.data, sizeof(*buf)),
			0UL);
	KUNIT_EXPECT_EQ(test, buf->cfg.count_ret, 1);
	KUNIT_EXPECT_EQ(test, buf->slice_info[0],
			RK_MPP_RKVENC_SLICE_LAST | 0x200);
	KUNIT_EXPECT_TRUE(test, list_empty(&session.active_jobs));
	KUNIT_EXPECT_EQ(test, session.active_job_count, 0U);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
}

static void rk_mpp_session_poll_irq_nonslice_kunit(struct kunit *test)
{
	struct rk_mpp_session session = {
		.active_job_count = 1,
	};
	struct mpp_request req = {
		.cmd = MPP_CMD_POLL_HW_IRQ,
		.size = 1,
	};
	struct rk_mpp_job *job;
	u8 payload = 0;

	mutex_init(&session.lock);
	INIT_LIST_HEAD(&session.active_jobs);
	init_waitqueue_head(&session.wait);
	req.data = rk_mpp_kunit_user_payload(test, &payload, sizeof(payload));
	KUNIT_ASSERT_NOT_NULL(test, req.data);

	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);

	job->session = &session;
	job->state = RK_MPP_JOB_DONE;
	job->result = 0;
	/* A job that ran was sealed; the reap reads back from that image. */
	job->reg_builder.state = RK_MPP_REG_BUILDER_SEALED;
	refcount_set(&job->refs, 2);
	INIT_LIST_HEAD(&job->session_link);
	list_add_tail(&job->session_link, &session.active_jobs);

	/* A non-slice job must not interpret the slice-result payload. */
	KUNIT_EXPECT_EQ(test, rk_mpp_session_poll_irq(&session, &req, 0), 0);
	KUNIT_EXPECT_TRUE(test, list_empty(&session.active_jobs));
	KUNIT_EXPECT_EQ(test, session.active_job_count, 0U);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
	KUNIT_EXPECT_EQ(test, rk_mpp_session_poll_irq(&session, &req, 0),
			-EIO);
}

static void rk_mpp_session_abort_jobs_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session session = {
		.active_job_count = 2,
	};
	struct rk_mpp_debug_event *done = NULL;
	struct device *hw_dev;
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *queued;
	struct rk_mpp_job *active;
	u32 i;
	int ret;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	session.srv = srv;
	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	mutex_init(&srv->sched_lock);
	spin_lock_init(&srv->rkvenc_dchs_lock);
	INIT_LIST_HEAD(&srv->queued_jobs);
	/* Every completion kicks the scheduler; it finds the queue empty. */
	INIT_WORK(&srv->sched_work, rk_mpp_scheduler_work);
	ret = kunit_add_action_or_reset(test,
					rk_mpp_kunit_cancel_service_work,
					srv);
	KUNIT_ASSERT_EQ(test, ret, 0);
	mutex_init(&session.lock);
	INIT_LIST_HEAD(&session.imports);
	INIT_LIST_HEAD(&session.active_jobs);
	init_waitqueue_head(&session.wait);
	hw->srv = srv;
	/* One selected-core reference per job. */
	refcount_set(&hw->refs, 2);

	queued = kunit_kzalloc(test, sizeof(*queued), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, queued);
	active = kunit_kzalloc(test, sizeof(*active), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, active);

	queued->session = &session;
	rk_mpp_activation_init(queued);
	queued->current_activation->selected_hw = hw;
	queued->state = RK_MPP_JOB_ACTIVE;
	queued->result = -EINPROGRESS;
	refcount_set(&queued->refs, 3);
	INIT_LIST_HEAD(&queued->link);
	INIT_LIST_HEAD(&queued->session_link);
	INIT_LIST_HEAD(&queued->sched_link);
	INIT_LIST_HEAD(&queued->rkvdec_ccu_node);
	list_add_tail(&queued->session_link, &session.active_jobs);
	list_add_tail(&queued->sched_link, &srv->queued_jobs);
	atomic_set(&hw->queued_job_count, 1);
	atomic_set(&srv->queued_job_count, 1);

	/*
	 * The scheduler worker has unqueued this job and holds its dispatch
	 * lease, but has not yet installed it on the core: it is neither
	 * queued nor active, and the worker's reference keeps it alive.
	 */
	active->session = &session;
	active->client_type = RK_MPP_DEVICE_RKVDEC;
	rk_mpp_activation_init(active);
	active->current_activation->selected_hw = hw;
	active->state = RK_MPP_JOB_ACTIVE;
	active->result = -EINPROGRESS;
	refcount_set(&active->refs, 2);
	INIT_LIST_HEAD(&active->link);
	INIT_LIST_HEAD(&active->session_link);
	INIT_LIST_HEAD(&active->sched_link);
	INIT_LIST_HEAD(&active->rkvdec_ccu_node);
	list_add_tail(&active->session_link, &session.active_jobs);
	session.rkvdec_dispatch_owner = active->current_activation;

	rk_mpp_session_abort_jobs(&session,
				  RK_MPP_TRANSITION_SESSION_RESET);

	KUNIT_EXPECT_TRUE(test, list_empty(&session.active_jobs));
	KUNIT_EXPECT_EQ(test, session.active_job_count, 0U);
	KUNIT_EXPECT_TRUE(test, list_empty(&srv->queued_jobs));
	KUNIT_EXPECT_TRUE(test, list_empty(&queued->session_link));
	KUNIT_EXPECT_TRUE(test, list_empty(&queued->sched_link));
	KUNIT_EXPECT_TRUE(test, list_empty(&active->session_link));
	KUNIT_EXPECT_TRUE(test, list_empty(&active->sched_link));
	KUNIT_EXPECT_EQ(test, queued->result, -ECANCELED);
	KUNIT_EXPECT_EQ(test, queued->state,
			(enum rk_mpp_job_state)RK_MPP_JOB_DONE);
	KUNIT_EXPECT_EQ(test, refcount_read(&queued->refs), 1);
	KUNIT_EXPECT_PTR_EQ(test, queued->current_activation->selected_hw,
			    NULL);
	KUNIT_EXPECT_EQ(test, atomic_read(&hw->queued_job_count), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->queued_job_count), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->aborted_job_count), 2);

	/*
	 * The abort unqueued only the first job, so it completed only that
	 * one.  The job the scheduler worker took is canceled and left
	 * intact for the worker, which still owns its completion.
	 */
	KUNIT_EXPECT_TRUE(test, active->canceled);
	KUNIT_EXPECT_EQ(test, active->result, -EINPROGRESS);
	KUNIT_EXPECT_EQ(test, active->state,
			(enum rk_mpp_job_state)RK_MPP_JOB_ACTIVE);
	KUNIT_EXPECT_EQ(test, refcount_read(&active->refs), 1);
	KUNIT_EXPECT_PTR_EQ(test, active->current_activation->selected_hw, hw);
	KUNIT_EXPECT_PTR_EQ(test, session.rkvdec_dispatch_owner,
			    active->current_activation);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);
	KUNIT_EXPECT_FALSE(test, completion_done(&hw->released));

	/*
	 * Give the core an identity and the service an event ring, so the
	 * completion below shows which core its DONE event names.
	 */
	hw_dev = kunit_kzalloc(test, sizeof(*hw_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hw_dev);
	device_initialize(hw_dev);
	hw_dev->init_name = "kunit-done-core";
	hw_dev->release = rk_mpp_kunit_device_release;
	ret = kunit_add_action_or_reset(test, rk_mpp_kunit_put_device, hw_dev);
	KUNIT_ASSERT_EQ(test, ret, 0);
	hw->match = &rk_mpp_rkvdec2_core;
	hw->dev = hw_dev;
	hw->core_id = 1;
	srv->debug_events = kunit_kcalloc(test, RK_MPP_DEBUG_EVENT_COUNT,
					  sizeof(*srv->debug_events),
					  GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv->debug_events);
	raw_spin_lock_init(&srv->debug_lock);
	WRITE_ONCE(srv->debug_ready, true);

	/* The worker's submit fails on the canceled job; it completes it. */
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_complete(active, -ECANCELED));
	for (i = 0; i < srv->debug_event_count; i++)
		if (srv->debug_events[i].type == RK_MPP_DEBUG_DONE)
			done = &srv->debug_events[i];
	KUNIT_ASSERT_NOT_NULL(test, done);
	KUNIT_EXPECT_EQ(test, done->core_id, 1);
	KUNIT_EXPECT_STREQ(test, done->dev_name, "kunit-done-core");
	KUNIT_EXPECT_EQ(test, done->result, -ECANCELED);
	KUNIT_EXPECT_EQ(test, active->result, -ECANCELED);
	KUNIT_EXPECT_EQ(test, active->state,
			(enum rk_mpp_job_state)RK_MPP_JOB_DONE);
	KUNIT_EXPECT_PTR_EQ(test, active->current_activation->selected_hw,
			    NULL);
	KUNIT_EXPECT_PTR_EQ(test, session.rkvdec_dispatch_owner, NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 0);
	KUNIT_EXPECT_TRUE(test, completion_done(&hw->released));
	KUNIT_EXPECT_EQ(test,
			rk_mpp_session_poll_job(&session,
						MPP_FLAGS_POLL_NON_BLOCK),
			-EIO);
}

static void rk_mpp_hw_abort_defers_to_frame_kunit(struct kunit *test)
{
	struct rk_mpp_hw *hw;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	hw->online = true;

	/* The verdict never depends on match data a fixture may lack. */
	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_hw_abort_defers_to_frame(hw,
							  RK_MPP_TRANSITION_SESSION_CLOSE));

	/* No core has an engine stop, so a reusable reset defers as well. */
	hw->match = &rk_mpp_rkvdec2_core;
	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_hw_abort_defers_to_frame(hw,
							  RK_MPP_TRANSITION_SESSION_CLOSE));
	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_hw_abort_defers_to_frame(hw,
							  RK_MPP_TRANSITION_SESSION_RESET));
	hw->match = &rk_mpp_rkvenc2_core;
	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_hw_abort_defers_to_frame(hw,
							  RK_MPP_TRANSITION_SESSION_CLOSE));
	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_hw_abort_defers_to_frame(hw,
							  RK_MPP_TRANSITION_SESSION_RESET));

	/* Only administrative cancels spare the frame. */
	hw->match = &rk_mpp_av1_core;
	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_hw_abort_defers_to_frame(hw,
							  RK_MPP_TRANSITION_SESSION_CLOSE));
	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_hw_abort_defers_to_frame(hw,
							  RK_MPP_TRANSITION_SESSION_RESET));
	hw->match = &rk_mpp_rkvdec2_core;
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_hw_abort_defers_to_frame(hw,
							   RK_MPP_TRANSITION_TIMEOUT));
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_hw_abort_defers_to_frame(hw,
							   RK_MPP_TRANSITION_IOMMU_FAULT));
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_hw_abort_defers_to_frame(hw,
							   RK_MPP_TRANSITION_REMOVE));
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_hw_abort_defers_to_frame(hw,
							   RK_MPP_TRANSITION_SHUTDOWN));

	/* A quarantined or offline core has no engine left to preserve. */
	hw->recovery_failed = true;
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_hw_abort_defers_to_frame(hw,
							   RK_MPP_TRANSITION_SESSION_CLOSE));
	hw->recovery_failed = false;
	hw->online = false;
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_hw_abort_defers_to_frame(hw,
							   RK_MPP_TRANSITION_SESSION_CLOSE));
}

static void rk_mpp_reset_session_public_cleanup_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session session = {
		.initialized = true,
		.active_job_count = 2,
	};
	struct rk_mpp_batch_state batch = {};
	struct mpp_request req = {
		.cmd = MPP_CMD_RESET_SESSION,
	};
	struct rk_mpp_import *import;
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *queued;
	struct rk_mpp_job *active;
	int ret;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	session.srv = srv;
	mutex_init(&srv->sched_lock);
	spin_lock_init(&srv->rkvenc_dchs_lock);
	INIT_LIST_HEAD(&srv->queued_jobs);
	/* Every completion kicks the scheduler; it finds the queue empty. */
	INIT_WORK(&srv->sched_work, rk_mpp_scheduler_work);
	ret = kunit_add_action_or_reset(test,
					rk_mpp_kunit_cancel_service_work,
					srv);
	KUNIT_ASSERT_EQ(test, ret, 0);
	mutex_init(&session.lock);
	mutex_init(&session.explicit_map_lock);
	INIT_LIST_HEAD(&session.imports);
	INIT_LIST_HEAD(&session.active_jobs);
	init_waitqueue_head(&session.wait);
	INIT_LIST_HEAD(&batch.jobs);
	hw->srv = srv;
	refcount_set(&hw->refs, 1);

	import = kzalloc(sizeof(*import), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, import);
	import->fd = 7;
	refcount_set(&import->refs, 2);
	INIT_LIST_HEAD(&import->link);
	list_add_tail(&import->link, &session.imports);

	queued = kunit_kzalloc(test, sizeof(*queued), GFP_KERNEL);
	active = kunit_kzalloc(test, sizeof(*active), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, queued);
	KUNIT_ASSERT_NOT_NULL(test, active);
	rk_mpp_activation_init(queued);
	rk_mpp_activation_init(active);

	queued->session = &session;
	queued->current_activation->selected_hw = hw;
	queued->state = RK_MPP_JOB_ACTIVE;
	queued->result = -EINPROGRESS;
	refcount_set(&queued->refs, 3);
	INIT_LIST_HEAD(&queued->link);
	INIT_LIST_HEAD(&queued->session_link);
	INIT_LIST_HEAD(&queued->sched_link);
	INIT_LIST_HEAD(&queued->rkvdec_ccu_node);
	list_add_tail(&queued->session_link, &session.active_jobs);
	list_add_tail(&queued->sched_link, &srv->queued_jobs);
	atomic_set(&hw->queued_job_count, 1);
	atomic_set(&srv->queued_job_count, 1);

	/*
	 * Unqueued by the scheduler worker and not yet on hardware: the
	 * worker holds the second reference and owns the completion.
	 */
	active->session = &session;
	active->state = RK_MPP_JOB_ACTIVE;
	active->result = -EINPROGRESS;
	refcount_set(&active->refs, 2);
	INIT_LIST_HEAD(&active->link);
	INIT_LIST_HEAD(&active->session_link);
	INIT_LIST_HEAD(&active->sched_link);
	INIT_LIST_HEAD(&active->rkvdec_ccu_node);
	list_add_tail(&active->session_link, &session.active_jobs);

	KUNIT_EXPECT_EQ(test,
			rk_mpp_process_request(&session, &req, &batch),
			0);
	KUNIT_EXPECT_TRUE(test, list_empty(&session.imports));
	KUNIT_EXPECT_EQ(test, refcount_read(&import->refs), 1);
	KUNIT_EXPECT_TRUE(test, list_empty(&session.active_jobs));
	KUNIT_EXPECT_EQ(test, session.active_job_count, 0U);
	KUNIT_EXPECT_TRUE(test, list_empty(&srv->queued_jobs));
	KUNIT_EXPECT_TRUE(test, list_empty(&queued->session_link));
	KUNIT_EXPECT_TRUE(test, list_empty(&queued->sched_link));
	KUNIT_EXPECT_TRUE(test, list_empty(&active->session_link));
	KUNIT_EXPECT_EQ(test, queued->result, -ECANCELED);
	KUNIT_EXPECT_EQ(test, refcount_read(&queued->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&active->refs), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&hw->queued_job_count), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->queued_job_count), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->aborted_job_count), 2);

	/* The reset cancels the worker's job but leaves it to the worker. */
	KUNIT_EXPECT_TRUE(test, active->canceled);
	KUNIT_EXPECT_EQ(test, active->result, -EINPROGRESS);
	KUNIT_EXPECT_EQ(test, active->state,
			(enum rk_mpp_job_state)RK_MPP_JOB_ACTIVE);
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_complete(active, -ECANCELED));
	KUNIT_EXPECT_EQ(test, active->result, -ECANCELED);
	KUNIT_EXPECT_EQ(test, active->state,
			(enum rk_mpp_job_state)RK_MPP_JOB_DONE);

	rk_mpp_import_put(import);
}

static void rk_mpp_reset_session_hw_active_import_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session;
	struct device *dev;
	struct rk_mpp_hw *hw;
	struct rk_mpp_batch_state batch = {};
	struct mpp_request req = {
		.cmd = MPP_CMD_RESET_SESSION,
	};
	struct rk_mpp_import *import;
	struct rk_mpp_job *active;
	int ret;

	/* Aborting the active job completes it and kicks the scheduler. */
	srv = rk_mpp_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	session = kunit_kzalloc(test, sizeof(*session), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	import = kzalloc(sizeof(*import), GFP_KERNEL);
	ret = kunit_add_action_or_reset(test, rk_mpp_kunit_kfree, import);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_NOT_NULL(test, import);
	active = kzalloc(sizeof(*active), GFP_KERNEL);
	ret = kunit_add_action_or_reset(test, rk_mpp_kunit_kfree, active);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_NOT_NULL(test, active);

	device_initialize(dev);
	dev->release = rk_mpp_kunit_device_release;
	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);
	pm_runtime_get_noresume(dev);

	session->srv = srv;
	session->initialized = true;
	session->active_job_count = 1;
	mutex_init(&session->lock);
	mutex_init(&session->explicit_map_lock);
	INIT_LIST_HEAD(&session->imports);
	INIT_LIST_HEAD(&session->active_jobs);
	init_waitqueue_head(&session->wait);
	refcount_set(&session->refs, 2);
	INIT_LIST_HEAD(&batch.jobs);

	hw->dev = dev;
	hw->srv = srv;
	hw->terminally_stopped = true;
	refcount_set(&hw->refs, 1);

	import->fd = 9;
	refcount_set(&import->refs, 3);
	INIT_LIST_HEAD(&import->link);
	list_add_tail(&import->link, &session->imports);

	active->session = session;
	rk_mpp_activation_init(active);
	active->current_activation->selected_hw = hw;
	/* Freed with the job by the production release path. */
	active->imports = kcalloc(1, sizeof(*active->imports), GFP_KERNEL);
	ret = kunit_add_action_or_reset(test, rk_mpp_kunit_kfree,
					active->imports);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_NOT_NULL(test, active->imports);
	active->imports[0] = import;
	active->import_count = 1;
	active->import_capacity = 1;
	active->state = RK_MPP_JOB_ACTIVE;
	active->result = -EINPROGRESS;
	refcount_set(&active->refs, 1);
	INIT_LIST_HEAD(&active->link);
	INIT_LIST_HEAD(&active->session_link);
	INIT_LIST_HEAD(&active->sched_link);
	INIT_LIST_HEAD(&active->rkvdec_ccu_node);
	list_add_tail(&active->session_link, &session->active_jobs);
	active->current_activation->generation = 1;
	active->current_activation->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&hw->active_ref,
						    active->current_activation));

	kunit_remove_action(test, rk_mpp_kunit_kfree, active->imports);
	kunit_remove_action(test, rk_mpp_kunit_kfree, active);
	kunit_remove_action(test, rk_mpp_kunit_kfree, import);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_process_request(session, &req, &batch),
			0);
	KUNIT_EXPECT_TRUE(test, list_empty(&session->imports));
	KUNIT_EXPECT_TRUE(test, list_empty(&session->active_jobs));
	KUNIT_EXPECT_EQ(test, session->active_job_count, 0U);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.activation, NULL);
	KUNIT_EXPECT_TRUE(test, completion_done(&hw->released));
	KUNIT_EXPECT_EQ(test, refcount_read(&session->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&import->refs), 1);

	rk_mpp_import_put(import);
	pm_runtime_disable(dev);
	put_device(dev);
}

static void rk_mpp_file_release_public_cleanup_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session;
	struct rk_mpp_import *import;
	struct rk_mpp_job *active;
	struct file file = {};
	int final_result = -EINPROGRESS;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	mutex_init(&srv->sched_lock);
	INIT_LIST_HEAD(&srv->queued_jobs);

	session = kzalloc(sizeof(*session), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	session->srv = srv;
	session->active_job_count = 1;
	mutex_init(&session->lock);
	mutex_init(&session->explicit_map_lock);
	INIT_LIST_HEAD(&session->imports);
	INIT_LIST_HEAD(&session->active_jobs);
	init_waitqueue_head(&session->wait);
	/* One reference for the open file and one for the job below. */
	refcount_set(&session->refs, 2);
	file.private_data = session;

	import = kzalloc(sizeof(*import), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, import);
	import->fd = 8;
	refcount_set(&import->refs, 2);
	INIT_LIST_HEAD(&import->link);
	list_add_tail(&import->link, &session->imports);

	active = kunit_kzalloc(test, sizeof(*active), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, active);
	active->session = session;
	rk_mpp_activation_init(active);
	active->state = RK_MPP_JOB_ACTIVE;
	active->result = -EINPROGRESS;
	refcount_set(&active->refs, 2);
	INIT_LIST_HEAD(&active->link);
	INIT_LIST_HEAD(&active->session_link);
	INIT_LIST_HEAD(&active->sched_link);
	INIT_LIST_HEAD(&active->rkvdec_ccu_node);
	list_add_tail(&active->session_link, &session->active_jobs);

	/*
	 * A completer has fixed this job's result and released its core, but
	 * has not published DONE yet.  It holds the second job reference.
	 */
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_finalize_result(active, 0,
							    &final_result));
	KUNIT_EXPECT_EQ(test, final_result, 0);

	KUNIT_EXPECT_EQ(test, rk_mpp_release(NULL, &file), 0);
	KUNIT_EXPECT_PTR_EQ(test, file.private_data, NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&import->refs), 1);
	KUNIT_EXPECT_TRUE(test, list_empty(&active->session_link));
	KUNIT_EXPECT_EQ(test, refcount_read(&active->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&session->refs), 1);

	/*
	 * The close cancels the job but neither completes it a second time
	 * nor overrides the result its completer already fixed; publishing
	 * DONE stays with that completer.
	 */
	KUNIT_EXPECT_TRUE(test, active->canceled);
	KUNIT_EXPECT_EQ(test, active->result, -EINPROGRESS);
	KUNIT_EXPECT_EQ(test, active->state,
			(enum rk_mpp_job_state)RK_MPP_JOB_ACTIVE);
	KUNIT_EXPECT_FALSE(test, active->current_activation->reason_mask &
				 BIT(RK_MPP_TRANSITION_SESSION_CLOSE));

	/* Drop the session reference the kunit-owned job stood in for. */
	rk_mpp_session_put(session);
	rk_mpp_import_put(import);
}

static void rk_mpp_debug_event_ring_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_debug_event event = {
		.type = RK_MPP_DEBUG_QUEUED,
	};
	u32 i;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	srv->debug_events = kunit_kcalloc(test, RK_MPP_DEBUG_EVENT_COUNT,
					  sizeof(*srv->debug_events), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv->debug_events);
	raw_spin_lock_init(&srv->debug_lock);
	for (i = 0; i < RK_MPP_DEBUG_EVENT_COUNT + 1; i++) {
		event.job_id = i + 1;
		rk_mpp_debug_ring_push(srv, &event);
	}

	KUNIT_EXPECT_EQ(test, srv->debug_event_count,
			(u32)RK_MPP_DEBUG_EVENT_COUNT);
	KUNIT_EXPECT_EQ(test, srv->debug_event_head, 1U);
	KUNIT_EXPECT_EQ(test, srv->debug_event_next_seq,
			(u64)RK_MPP_DEBUG_EVENT_COUNT + 1);
	KUNIT_EXPECT_EQ(test, srv->debug_events[0].job_id,
			(u32)RK_MPP_DEBUG_EVENT_COUNT + 1);
	KUNIT_EXPECT_EQ(test, srv->debug_events[1].job_id, 2U);
}

static void rk_mpp_cluster_registry_kunit(struct kunit *test)
{
	struct rk_mpp_cluster *clusters[RK_MPP_MAX_CLUSTERS];
	struct device_node *identities[RK_MPP_MAX_CLUSTERS + 1];
	struct device_node *identity;
	struct rk_mpp_cluster *cluster;
	struct rk_mpp_service *srv;
	bool added;
	u32 i;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	mutex_init(&srv->hw_lock);
	for (i = 0; i < ARRAY_SIZE(identities); i++) {
		identities[i] = kunit_kzalloc(test, 1, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, identities[i]);
	}

	for (i = 0; i < ARRAY_SIZE(clusters); i++) {
		mutex_lock(&srv->hw_lock);
		clusters[i] = rk_mpp_cluster_get_locked(srv, identities[i],
							&added);
		mutex_unlock(&srv->hw_lock);
		KUNIT_ASSERT_FALSE(test, IS_ERR(clusters[i]));
		KUNIT_EXPECT_TRUE(test, added);
	}
	KUNIT_EXPECT_EQ(test, srv->cluster_count,
			(u32)RK_MPP_MAX_CLUSTERS);

	mutex_lock(&srv->hw_lock);
	cluster = rk_mpp_cluster_get_locked(srv, identities[0], &added);
	mutex_unlock(&srv->hw_lock);
	KUNIT_EXPECT_PTR_EQ(test, cluster, clusters[0]);
	KUNIT_EXPECT_FALSE(test, added);

	mutex_lock(&srv->hw_lock);
	identity = identities[RK_MPP_MAX_CLUSTERS];
	cluster = rk_mpp_cluster_get_locked(srv, identity, &added);
	mutex_unlock(&srv->hw_lock);
	KUNIT_EXPECT_TRUE(test, IS_ERR(cluster));
	KUNIT_EXPECT_EQ(test, PTR_ERR(cluster), -ENOSPC);
	KUNIT_EXPECT_EQ(test, srv->cluster_count,
			(u32)RK_MPP_MAX_CLUSTERS);
}

static void rk_mpp_cluster_membership_kunit(struct kunit *test)
{
	struct rk_mpp_dma_group *dma0;
	struct rk_mpp_dma_group *dma1;
	struct rk_mpp_reset_domain *other_domain;
	struct rk_mpp_reset_domain *domain;
	struct device_node *identity;
	struct rk_mpp_cluster *cluster;
	struct rk_mpp_service *srv;
	struct rk_mpp_hw *wrong_domain;
	struct rk_mpp_hw *wrong_type;
	struct rk_mpp_hw *duplicate;
	struct rk_mpp_hw *core0;
	struct rk_mpp_hw *core1;
	struct rk_mpp_hw *ccu;
	struct device *ccu_dev;
	struct device *duplicate_dev;
	u32 dma_group_count;
	int core0_ret;
	int core1_ret;
	int duplicate_ret;
	int ret;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	identity = kunit_kzalloc(test, sizeof(*identity), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, identity);
	cluster = kunit_kzalloc(test, sizeof(*cluster), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cluster);
	domain = kunit_kzalloc(test, sizeof(*domain), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, domain);
	other_domain = kunit_kzalloc(test, sizeof(*other_domain), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, other_domain);
	dma0 = kunit_kzalloc(test, sizeof(*dma0), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dma0);
	dma1 = kunit_kzalloc(test, sizeof(*dma1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dma1);
	core0 = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, core0);
	core1 = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, core1);
	ccu = rk_mpp_kunit_alloc_hw(test, true);
	KUNIT_ASSERT_NOT_NULL(test, ccu);
	duplicate = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, duplicate);
	wrong_type = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, wrong_type);
	wrong_domain = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, wrong_domain);
	ccu_dev = kunit_kzalloc(test, sizeof(*ccu_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_dev);
	duplicate_dev = kunit_kzalloc(test, sizeof(*duplicate_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, duplicate_dev);

	mutex_init(&srv->hw_lock);
	rk_mpp_cluster_init(cluster, identity);
	rk_mpp_reset_domain_init(domain, identity);
	rk_mpp_reset_domain_init(other_domain, identity);
	ccu_dev->of_node = identity;
	duplicate_dev->of_node = identity;

	core0->srv = srv;
	core0->match = &rk_mpp_rkvdec2_core;
	core0->ccu_node = identity;
	core0->reset_domain = domain;
	core0->dma_group = dma0;
	core1->srv = srv;
	core1->match = &rk_mpp_rkvdec2_core;
	core1->ccu_node = identity;
	core1->reset_domain = domain;
	core1->dma_group = dma1;
	ccu->srv = srv;
	ccu->dev = ccu_dev;
	ccu->match = &rk_mpp_rkvdec2_ccu;
	ccu->reset_domain = domain;
	ccu->online = true;
	INIT_LIST_HEAD(&ccu->link);
	duplicate->srv = srv;
	duplicate->dev = duplicate_dev;
	duplicate->match = &rk_mpp_rkvdec2_ccu;
	duplicate->reset_domain = domain;
	wrong_type->srv = srv;
	wrong_type->match = &rk_mpp_rkvenc2_core;
	wrong_type->ccu_node = identity;
	wrong_type->reset_domain = domain;
	wrong_domain->srv = srv;
	wrong_domain->match = &rk_mpp_rkvdec2_core;
	wrong_domain->ccu_node = identity;
	wrong_domain->reset_domain = other_domain;

	/* Core-first and coordinator-first probe orders share the same view. */
	mutex_lock(&srv->hw_lock);
	ret = rk_mpp_cluster_register_member_locked(cluster, core0);
	mutex_unlock(&srv->hw_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, cluster->member_count, 1U);
	KUNIT_EXPECT_EQ(test, cluster->core_count, 1U);
	KUNIT_EXPECT_PTR_EQ(test, cluster->reset_domain, domain);

	mutex_lock(&srv->hw_lock);
	ret = rk_mpp_cluster_register_member_locked(cluster, core1);
	mutex_unlock(&srv->hw_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	mutex_lock(&srv->hw_lock);
	dma_group_count = rk_mpp_cluster_dma_group_count_locked(cluster);
	mutex_unlock(&srv->hw_lock);
	KUNIT_EXPECT_EQ(test, dma_group_count, 2U);

	mutex_lock(&srv->hw_lock);
	ret = rk_mpp_cluster_register_member_locked(cluster, ccu);
	mutex_unlock(&srv->hw_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_PTR_EQ(test, cluster->coordinator, ccu);
	KUNIT_EXPECT_EQ(test, cluster->member_count, 3U);

	mutex_lock(&srv->hw_lock);
	ret = rk_mpp_cluster_register_member_locked(cluster, duplicate);
	mutex_unlock(&srv->hw_lock);
	KUNIT_EXPECT_EQ(test, ret, -EEXIST);
	mutex_lock(&srv->hw_lock);
	ret = rk_mpp_cluster_register_member_locked(cluster, wrong_type);
	mutex_unlock(&srv->hw_lock);
	KUNIT_EXPECT_EQ(test, ret, -EXDEV);
	mutex_lock(&srv->hw_lock);
	ret = rk_mpp_cluster_register_member_locked(cluster, wrong_domain);
	mutex_unlock(&srv->hw_lock);
	KUNIT_EXPECT_EQ(test, ret, -EXDEV);

	/* A draining, unpublished coordinator may overlap its replacement. */
	WRITE_ONCE(ccu->online, false);
	mutex_lock(&srv->hw_lock);
	ret = rk_mpp_cluster_register_member_locked(cluster, duplicate);
	mutex_unlock(&srv->hw_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_PTR_EQ(test, cluster->coordinator, duplicate);
	KUNIT_EXPECT_EQ(test, cluster->member_count, 4U);
	mutex_lock(&srv->hw_lock);
	ret = rk_mpp_cluster_unregister_member_locked(ccu);
	mutex_unlock(&srv->hw_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_PTR_EQ(test, cluster->coordinator, duplicate);
	KUNIT_EXPECT_EQ(test, cluster->member_count, 3U);

	mutex_lock(&srv->hw_lock);
	duplicate_ret = rk_mpp_cluster_unregister_member_locked(duplicate);
	core1_ret = rk_mpp_cluster_unregister_member_locked(core1);
	core0_ret = rk_mpp_cluster_unregister_member_locked(core0);
	mutex_unlock(&srv->hw_lock);
	KUNIT_EXPECT_EQ(test, duplicate_ret, 0);
	KUNIT_EXPECT_EQ(test, core1_ret, 0);
	KUNIT_EXPECT_EQ(test, core0_ret, 0);
	KUNIT_EXPECT_TRUE(test, list_empty(&cluster->members));
	KUNIT_EXPECT_EQ(test, cluster->member_count, 0U);
	KUNIT_EXPECT_PTR_EQ(test, cluster->reset_domain, NULL);

	/* Rebuild the same stable slot in coordinator-first probe order. */
	mutex_lock(&srv->hw_lock);
	duplicate_ret =
		rk_mpp_cluster_register_member_locked(cluster, duplicate);
	core0_ret = rk_mpp_cluster_register_member_locked(cluster, core0);
	mutex_unlock(&srv->hw_lock);
	KUNIT_ASSERT_EQ(test, duplicate_ret, 0);
	KUNIT_ASSERT_EQ(test, core0_ret, 0);
	KUNIT_EXPECT_PTR_EQ(test, cluster->coordinator, duplicate);
	KUNIT_EXPECT_EQ(test, cluster->member_count, 2U);

	mutex_lock(&srv->hw_lock);
	core0_ret = rk_mpp_cluster_unregister_member_locked(core0);
	duplicate_ret = rk_mpp_cluster_unregister_member_locked(duplicate);
	mutex_unlock(&srv->hw_lock);
	KUNIT_EXPECT_EQ(test, core0_ret, 0);
	KUNIT_EXPECT_EQ(test, duplicate_ret, 0);
	KUNIT_EXPECT_TRUE(test, list_empty(&cluster->members));
}

struct rk_mpp_kunit_reset_trace {
	struct rk_mpp_hw *targets[2 * (RK_MPP_RKVDEC_MAX_CCU_CORES + 1)];
	bool deassert[2 * (RK_MPP_RKVDEC_MAX_CCU_CORES + 1)];
	u32 count;
	u32 fail_at;
	int fail_error;
};

static int
rk_mpp_kunit_reset_record(struct rk_mpp_reset_domain *domain,
			  struct rk_mpp_hw *hw, bool deassert)
{
	struct rk_mpp_kunit_reset_trace *trace = domain->backend_data;
	u32 index = trace->count++;

	if (WARN_ON_ONCE(index >= ARRAY_SIZE(trace->targets)))
		return -EOVERFLOW;
	trace->targets[index] = hw;
	trace->deassert[index] = deassert;
	if (index == trace->fail_at)
		return trace->fail_error;

	return 0;
}

static int
rk_mpp_kunit_reset_assert(struct rk_mpp_reset_domain *domain,
			  struct rk_mpp_hw *hw)
{
	return rk_mpp_kunit_reset_record(domain, hw, false);
}

static int
rk_mpp_kunit_reset_deassert(struct rk_mpp_reset_domain *domain,
			    struct rk_mpp_hw *hw)
{
	return rk_mpp_kunit_reset_record(domain, hw, true);
}

static const struct rk_mpp_reset_backend_ops rk_mpp_kunit_reset_ops = {
	.assert = rk_mpp_kunit_reset_assert,
	.deassert = rk_mpp_kunit_reset_deassert,
};

static atomic_t rk_mpp_kunit_iotlb_flush_count;

static void rk_mpp_kunit_count_iotlb_flush(struct iommu_domain *domain)
{
	atomic_inc(&rk_mpp_kunit_iotlb_flush_count);
}

static void rk_mpp_cluster_dma_recovery_kunit(struct kunit *test)
{
	static const struct iommu_domain_ops iommu_ops = {
		.flush_iotlb_all = rk_mpp_kunit_count_iotlb_flush,
	};
	struct rk_mpp_rkvdec2_stop_core cores[3] = {};
	struct rk_mpp_cluster_recovery_result result;
	struct rk_mpp_cluster_reset_request request;
	struct rk_mpp_cluster_dma_set set;
	struct rk_mpp_dma_group *group0;
	struct rk_mpp_dma_group *group1;
	struct rk_mpp_service *srv;
	struct iommu_domain *domain0;
	struct iommu_domain *domain1;
	struct rk_mpp_hw *failed_hw;
	struct rk_mpp_hw *core0;
	struct rk_mpp_hw *core1;
	struct rk_mpp_hw *core2;
	struct rk_mpp_hw *ccu;
	int ret;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	group0 = kunit_kzalloc(test, sizeof(*group0), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, group0);
	group1 = kunit_kzalloc(test, sizeof(*group1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, group1);
	domain0 = kunit_kzalloc(test, sizeof(*domain0), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, domain0);
	domain1 = kunit_kzalloc(test, sizeof(*domain1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, domain1);
	core0 = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, core0);
	core1 = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, core1);
	core2 = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, core2);
	ccu = rk_mpp_kunit_alloc_hw(test, true);
	KUNIT_ASSERT_NOT_NULL(test, ccu);

	/*
	 * The fixture cores have no struct device, so the real providers
	 * cannot serve them. Providerless cores take the generic flush, which
	 * the fixture ops count once per refreshed participant.
	 */
	atomic_set(&rk_mpp_kunit_iotlb_flush_count, 0);
	domain0->ops = &iommu_ops;
	domain1->ops = &iommu_ops;
	mutex_init(&srv->dma_group_lock);
	group0->dma_domain = domain0;
	group1->dma_domain = domain1;
	core0->srv = srv;
	core0->dma_group = group0;
	core0->iommu_domain = domain0;
	core0->iommu_provider = RK_MPP_IOMMU_NONE;
	core1->srv = srv;
	core1->dma_group = group0;
	core1->iommu_domain = domain0;
	core1->iommu_provider = RK_MPP_IOMMU_NONE;
	core2->srv = srv;
	core2->dma_group = group1;
	core2->iommu_domain = domain1;
	core2->iommu_provider = RK_MPP_IOMMU_NONE;
	ccu->srv = srv;
	cores[0].hw = core0;
	cores[1].hw = core1;
	cores[2].hw = core2;
	request.ccu = ccu;
	request.cores = cores;
	request.count = ARRAY_SIZE(cores);

	rk_mpp_recovery_result_init(&result);
	mutex_lock(&ccu->ccu_recovery_lock);
	mutex_lock(&ccu->run_lock);
	ret = rk_mpp_cluster_collect_dma(&request, &set);
	result.dma_group_count = set.count;
	if (!ret)
		ret = rk_mpp_cluster_refresh_dma(&request, &set, &result,
						 &failed_hw);
	mutex_unlock(&ccu->run_lock);
	mutex_unlock(&ccu->ccu_recovery_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, set.count, 2U);
	KUNIT_EXPECT_EQ(test, result.dma_group_count, 2U);
	KUNIT_EXPECT_EQ(test, result.dma_group_refresh_count, 2U);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->iommu_refresh_count), 2);
	/* core1 shares group0 with core0 but owns a separately reset MMU. */
	KUNIT_EXPECT_EQ(test, atomic_read(&rk_mpp_kunit_iotlb_flush_count), 3);
	KUNIT_EXPECT_PTR_EQ(test, failed_hw, NULL);

	WRITE_ONCE(group1->isolated, true);
	rk_mpp_recovery_result_init(&result);
	mutex_lock(&ccu->ccu_recovery_lock);
	mutex_lock(&ccu->run_lock);
	ret = rk_mpp_cluster_collect_dma(&request, &set);
	result.dma_group_count = set.count;
	if (!ret)
		ret = rk_mpp_cluster_refresh_dma(&request, &set, &result,
						 &failed_hw);
	mutex_unlock(&ccu->run_lock);
	mutex_unlock(&ccu->ccu_recovery_lock);
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_EQ(test, result.dma_group_count, 2U);
	KUNIT_EXPECT_EQ(test, result.dma_group_refresh_count, 1U);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->iommu_refresh_count), 3);
	KUNIT_EXPECT_EQ(test, atomic_read(&rk_mpp_kunit_iotlb_flush_count), 5);
	KUNIT_EXPECT_PTR_EQ(test, failed_hw, core2);
	KUNIT_EXPECT_EQ(test, rk_mpp_cluster_isolated_dma_count(&set), 1U);

	/*
	 * A Rockchip restore can fail where the flush it replaced could not,
	 * and a sibling's failure must fail the group its owner already
	 * refreshed. The provider rejects the device-less core with -ENODEV.
	 */
	WRITE_ONCE(group1->isolated, false);
	rk_mpp_recovery_result_init(&result);
	mutex_lock(&ccu->ccu_recovery_lock);
	mutex_lock(&ccu->run_lock);
	ret = rk_mpp_cluster_collect_dma(&request, &set);
	result.dma_group_count = set.count;
	core1->iommu_provider = RK_MPP_IOMMU_ROCKCHIP;
	if (!ret)
		ret = rk_mpp_cluster_refresh_dma(&request, &set, &result,
						 &failed_hw);
	mutex_unlock(&ccu->run_lock);
	mutex_unlock(&ccu->ccu_recovery_lock);
	KUNIT_EXPECT_EQ(test, ret, -ENODEV);
	KUNIT_EXPECT_EQ(test, result.dma_group_count, 2U);
	KUNIT_EXPECT_EQ(test, result.dma_group_refresh_count, 0U);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->iommu_refresh_count), 4);
	KUNIT_EXPECT_EQ(test, atomic_read(&rk_mpp_kunit_iotlb_flush_count), 6);
	KUNIT_EXPECT_PTR_EQ(test, failed_hw, core1);
}

static void rk_mpp_cluster_recovery_result_kunit(struct kunit *test)
{
	struct rk_mpp_cluster_recovery_result result;
	struct rk_mpp_kunit_reset_trace *trace;
	struct rk_mpp_reset_domain *domain;
	struct rk_mpp_service *srv;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *job;
	u32 *ccu_regs;
	int ret;

	trace = kunit_kzalloc(test, sizeof(*trace), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, trace);
	domain = kunit_kzalloc(test, sizeof(*domain), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, domain);
	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);

	rk_mpp_reset_domain_init(domain, NULL);
	domain->backend_ops = &rk_mpp_kunit_reset_ops;
	domain->backend_data = trace;
	hw->srv = srv;
	hw->match = &rk_mpp_rkvdec2_core;
	hw->resets = (struct reset_control *)&hw->reset_pulse_active;
	hw->online = true;
	/* The recovery pulse revokes the register lease under regs_lock. */
	trace->fail_at = U32_MAX;
	ret = rk_mpp_reset_domain_register_member(domain, hw);
	KUNIT_ASSERT_EQ(test, ret, 0);

	mutex_lock(&hw->run_lock);
	ret = rk_mpp_hw_stop_and_recover(hw, NULL, &result);
	mutex_unlock(&hw->run_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, result.reset_effect,
			(enum rk_mpp_reset_effect)
			RK_MPP_RESET_TRANSLATIONS_LOST);
	KUNIT_EXPECT_EQ(test, result.reset_epoch, 1ULL);
	KUNIT_EXPECT_EQ(test, result.reset_error, 0);
	KUNIT_EXPECT_EQ(test, result.refresh_error, 0);
	KUNIT_EXPECT_EQ(test, result.isolation_error, 0);
	KUNIT_EXPECT_EQ(test, result.dma_group_count, 0U);
	KUNIT_EXPECT_EQ(test, result.dma_group_refresh_count, 0U);
	KUNIT_EXPECT_EQ(test, result.dma_group_isolation_count, 0U);
	KUNIT_EXPECT_TRUE(test, result.quiesced);
	KUNIT_EXPECT_TRUE(test, result.reusable);
	KUNIT_EXPECT_EQ(test, trace->count, 2U);
	KUNIT_EXPECT_EQ(test, hw->register_reset_epoch, 1ULL);

	/* An unbind resets the core offline; the coordinator still gets it back. */
	ccu = rk_mpp_kunit_alloc_hw(test, true);
	KUNIT_ASSERT_NOT_NULL(test, ccu);
	ccu_regs = kunit_kzalloc(test, RK_MPP_RKVDEC_CCU_CORE_ERR_BASE +
				 sizeof(*ccu_regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_regs);
	ccu->regs[0] = (void __iomem *)ccu_regs;
	ccu->reg_size[0] = RK_MPP_RKVDEC_CCU_CORE_ERR_BASE + sizeof(*ccu_regs);
	atomic_set(&ccu->power_count, 1);
	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_mpp_activation_init(job);
	job->current_activation->selected_hw = hw;
	rk_mpp_job_resources(job)->rkvdec_ccu = ccu;
	hw->core_mask = 0x00030000;
	hw->online = false;
	mutex_lock(&hw->run_lock);
	ret = rk_mpp_rkvdec2_reset_soft_ccu_job(job, &result);
	mutex_unlock(&hw->run_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_FALSE(test, result.reusable);
	KUNIT_EXPECT_EQ(test, trace->count, 4U);
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_CORE_ERR_BASE / sizeof(*ccu_regs)],
			hw->core_mask & RK_MPP_RKVDEC_CCU_CORE_RW_MASK);
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE / sizeof(*ccu_regs)],
			hw->core_mask & RK_MPP_RKVDEC_CCU_CORE_RW_MASK);
	hw->online = true;

	WRITE_ONCE(hw->terminally_stopped, true);
	mutex_lock(&hw->run_lock);
	ret = rk_mpp_hw_stop_and_recover(hw, NULL, &result);
	mutex_unlock(&hw->run_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, result.reset_effect,
			(enum rk_mpp_reset_effect)
			RK_MPP_RESET_TERMINALLY_ISOLATED);
	KUNIT_EXPECT_EQ(test, result.reset_epoch, 0ULL);
	KUNIT_EXPECT_TRUE(test, result.quiesced);
	KUNIT_EXPECT_FALSE(test, result.reusable);
	KUNIT_EXPECT_EQ(test, trace->count, 4U);

	KUNIT_EXPECT_EQ(test, rk_mpp_reset_domain_unregister_member(hw), 0);
}

static void rk_mpp_cluster_reset_group_kunit(struct kunit *test)
{
	struct rk_mpp_rkvdec2_stop_core cores[2] = {};
	struct rk_mpp_cluster_reset_request request;
	struct rk_mpp_cluster_reset_result result;
	struct rk_mpp_kunit_reset_trace *trace;
	struct rk_mpp_reset_domain *domain;
	struct rk_mpp_cluster *cluster;
	struct rk_mpp_service *srv;
	struct rk_mpp_hw *core0;
	struct rk_mpp_hw *core1;
	struct rk_mpp_hw *ccu;
	struct device_node *identity;
	struct device *ccu_dev;
	int ret;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	domain = kunit_kzalloc(test, sizeof(*domain), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, domain);
	cluster = kunit_kzalloc(test, sizeof(*cluster), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cluster);
	trace = kunit_kzalloc(test, sizeof(*trace), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, trace);
	core0 = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, core0);
	core1 = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, core1);
	ccu = rk_mpp_kunit_alloc_hw(test, true);
	KUNIT_ASSERT_NOT_NULL(test, ccu);
	identity = kunit_kzalloc(test, sizeof(*identity), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, identity);
	ccu_dev = kunit_kzalloc(test, sizeof(*ccu_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_dev);

	mutex_init(&srv->hw_lock);
	rk_mpp_reset_domain_init(domain, identity);
	domain->backend_ops = &rk_mpp_kunit_reset_ops;
	domain->backend_data = trace;
	rk_mpp_cluster_init(cluster, identity);
	ccu_dev->of_node = identity;

	core0->srv = srv;
	core0->match = &rk_mpp_rkvdec2_core;
	core0->ccu_node = identity;
	core0->resets = (struct reset_control *)&core0->reset_pulse_active;
	INIT_LIST_HEAD(&core0->link);
	core1->srv = srv;
	core1->match = &rk_mpp_rkvdec2_core;
	core1->ccu_node = identity;
	core1->resets = (struct reset_control *)&core1->reset_pulse_active;
	INIT_LIST_HEAD(&core1->link);
	ccu->srv = srv;
	ccu->dev = ccu_dev;
	ccu->match = &rk_mpp_rkvdec2_ccu;
	ccu->resets = (struct reset_control *)&ccu->reset_pulse_active;
	INIT_LIST_HEAD(&ccu->link);
	/* The group reset revokes every member's lease under its regs_lock. */

	KUNIT_ASSERT_EQ(test,
			rk_mpp_reset_domain_register_member(domain, core0), 0);
	KUNIT_ASSERT_EQ(test,
			rk_mpp_reset_domain_register_member(domain, core1), 0);
	KUNIT_ASSERT_EQ(test,
			rk_mpp_reset_domain_register_member(domain, ccu), 0);
	mutex_lock(&srv->hw_lock);
	ret = rk_mpp_cluster_register_member_locked(cluster, core0);
	if (!ret)
		ret = rk_mpp_cluster_register_member_locked(cluster, core1);
	if (!ret)
		ret = rk_mpp_cluster_register_member_locked(cluster, ccu);
	mutex_unlock(&srv->hw_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);

	cores[0].hw = core0;
	cores[1].hw = core1;
	request.cluster = cluster;
	request.ccu = ccu;
	request.cores = cores;
	request.count = ARRAY_SIZE(cores);
	trace->fail_at = U32_MAX;
	mutex_lock(&ccu->ccu_recovery_lock);
	mutex_lock(&ccu->run_lock);
	ret = rk_mpp_cluster_reset_group(&request, &result);
	mutex_unlock(&ccu->run_lock);
	mutex_unlock(&ccu->ccu_recovery_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, result.epoch, 1ULL);
	KUNIT_EXPECT_EQ(test, domain->reset_domain_epoch, 1ULL);
	KUNIT_EXPECT_EQ(test, trace->count, 6U);
	KUNIT_EXPECT_PTR_EQ(test, trace->targets[0], core0);
	KUNIT_EXPECT_PTR_EQ(test, trace->targets[1], core1);
	KUNIT_EXPECT_PTR_EQ(test, trace->targets[2], ccu);
	KUNIT_EXPECT_PTR_EQ(test, trace->targets[3], core0);
	KUNIT_EXPECT_PTR_EQ(test, trace->targets[4], core1);
	KUNIT_EXPECT_PTR_EQ(test, trace->targets[5], ccu);
	KUNIT_EXPECT_FALSE(test, trace->deassert[0]);
	KUNIT_EXPECT_FALSE(test, trace->deassert[1]);
	KUNIT_EXPECT_FALSE(test, trace->deassert[2]);
	KUNIT_EXPECT_TRUE(test, trace->deassert[3]);
	KUNIT_EXPECT_TRUE(test, trace->deassert[4]);
	KUNIT_EXPECT_TRUE(test, trace->deassert[5]);
	KUNIT_EXPECT_EQ(test, atomic_read(&core0->reset_pulse_active), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&core1->reset_pulse_active), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&ccu->reset_pulse_active), 0);
	KUNIT_EXPECT_EQ(test, core0->register_reset_epoch, 1ULL);
	KUNIT_EXPECT_EQ(test, core1->register_reset_epoch, 1ULL);
	KUNIT_EXPECT_EQ(test, ccu->register_reset_epoch, 1ULL);

	memset(cores, 0, sizeof(cores));
	cores[0].hw = core0;
	cores[1].hw = core1;
	memset(trace, 0, sizeof(*trace));
	trace->fail_at = 1;
	trace->fail_error = -EIO;
	mutex_lock(&ccu->ccu_recovery_lock);
	mutex_lock(&ccu->run_lock);
	ret = rk_mpp_cluster_reset_group(&request, &result);
	mutex_unlock(&ccu->run_lock);
	mutex_unlock(&ccu->ccu_recovery_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, result.epoch, 2ULL);
	KUNIT_EXPECT_EQ(test, domain->reset_domain_state,
			(enum rk_mpp_reset_domain_state)
			RK_MPP_RESET_DOMAIN_FAILED);
	KUNIT_EXPECT_EQ(test, trace->count, 5U);
	KUNIT_EXPECT_PTR_EQ(test, trace->targets[0], core0);
	KUNIT_EXPECT_PTR_EQ(test, trace->targets[1], core1);
	KUNIT_EXPECT_PTR_EQ(test, trace->targets[2], ccu);
	KUNIT_EXPECT_PTR_EQ(test, trace->targets[3], core0);
	KUNIT_EXPECT_PTR_EQ(test, trace->targets[4], ccu);
	KUNIT_EXPECT_EQ(test, atomic_read(&core0->reset_pulse_active), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&core1->reset_pulse_active), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&ccu->reset_pulse_active), 0);
	KUNIT_EXPECT_EQ(test, core0->register_reset_epoch, 2ULL);
	KUNIT_EXPECT_EQ(test, core1->register_reset_epoch, 2ULL);
	KUNIT_EXPECT_EQ(test, ccu->register_reset_epoch, 2ULL);

	WRITE_ONCE(core1->cluster, NULL);
	memset(trace, 0, sizeof(*trace));
	trace->fail_at = U32_MAX;
	mutex_lock(&ccu->ccu_recovery_lock);
	mutex_lock(&ccu->run_lock);
	ret = rk_mpp_cluster_reset_group(&request, &result);
	mutex_unlock(&ccu->run_lock);
	mutex_unlock(&ccu->ccu_recovery_lock);
	KUNIT_EXPECT_EQ(test, ret, -EXDEV);
	KUNIT_EXPECT_EQ(test, domain->reset_domain_epoch, 2ULL);
	KUNIT_EXPECT_EQ(test, trace->count, 0U);
	WRITE_ONCE(core1->cluster, cluster);
}

static void rk_mpp_reset_domain_registry_kunit(struct kunit *test)
{
	struct rk_mpp_reset_domain *domains[RK_MPP_MAX_RESET_DOMAINS];
	struct device_node *identities[RK_MPP_MAX_RESET_DOMAINS + 1];
	struct device_node *identity;
	struct rk_mpp_reset_domain *domain;
	struct rk_mpp_service *srv;
	struct rk_mpp_hw *hw;
	bool added;
	int ret;
	u32 i;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	mutex_init(&srv->hw_lock);

	for (i = 0; i < ARRAY_SIZE(identities); i++) {
		identities[i] = kunit_kzalloc(test, 1, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, identities[i]);
	}

	for (i = 0; i < ARRAY_SIZE(domains); i++) {
		identity = identities[i];
		mutex_lock(&srv->hw_lock);
		domains[i] = rk_mpp_reset_domain_get_locked(srv, identity, &added);
		mutex_unlock(&srv->hw_lock);
		KUNIT_ASSERT_FALSE(test, IS_ERR(domains[i]));
		KUNIT_EXPECT_TRUE(test, added);
	}
	KUNIT_EXPECT_EQ(test, srv->reset_domain_count,
			(u32)RK_MPP_MAX_RESET_DOMAINS);

	mutex_lock(&srv->hw_lock);
	domain = rk_mpp_reset_domain_get_locked(srv, identities[0], &added);
	mutex_unlock(&srv->hw_lock);
	KUNIT_EXPECT_PTR_EQ(test, domain, domains[0]);
	KUNIT_EXPECT_FALSE(test, added);

	identity = identities[RK_MPP_MAX_RESET_DOMAINS];
	mutex_lock(&srv->hw_lock);
	domain = rk_mpp_reset_domain_get_locked(srv, identity, &added);
	mutex_unlock(&srv->hw_lock);
	KUNIT_EXPECT_TRUE(test, IS_ERR(domain));
	KUNIT_EXPECT_EQ(test, PTR_ERR(domain), -ENOSPC);
	KUNIT_EXPECT_EQ(test, srv->reset_domain_count,
			(u32)RK_MPP_MAX_RESET_DOMAINS);
	KUNIT_EXPECT_PTR_EQ(test, hw->reset_domain, NULL);

	ret = rk_mpp_reset_domain_register_member(domains[0], hw);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, domains[0]->reset_domain_member_count, 1U);
	KUNIT_EXPECT_EQ(test, rk_mpp_reset_domain_unregister_member(hw), 0);
	ret = rk_mpp_reset_domain_register_member(domains[1], hw);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_PTR_EQ(test, hw->reset_domain, domains[1]);
	KUNIT_EXPECT_EQ(test, domains[0]->reset_domain_member_count, 0U);
	KUNIT_EXPECT_EQ(test, domains[1]->reset_domain_member_count, 1U);
	KUNIT_EXPECT_EQ(test, rk_mpp_reset_domain_unregister_member(hw), 0);
}

static void rk_mpp_reset_domain_state_kunit(struct kunit *test)
{
	struct rk_mpp_reset_domain *domain;
	struct rk_mpp_hw *owner;
	struct rk_mpp_hw *peer;
	u64 epoch;
	int ret;

	domain = kunit_kzalloc(test, sizeof(*domain), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, domain);
	owner = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, owner);
	peer = rk_mpp_kunit_alloc_hw(test, false);
	KUNIT_ASSERT_NOT_NULL(test, peer);

	rk_mpp_reset_domain_init(domain, NULL);
	owner->core_id = 2;
	peer->core_id = 3;
	owner->online = true;
	peer->online = true;

	ret = rk_mpp_reset_domain_register_member(domain, owner);
	KUNIT_ASSERT_EQ(test, ret, 0);
	ret = rk_mpp_reset_domain_register_member(domain, peer);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, domain->reset_domain_member_count, 2U);
	KUNIT_EXPECT_PTR_EQ(test, owner->reset_domain, domain);
	KUNIT_EXPECT_PTR_EQ(test, peer->reset_domain, domain);
	ret = rk_mpp_reset_domain_register_member(domain, owner);
	KUNIT_EXPECT_EQ(test, ret, -EEXIST);

	ret = rk_mpp_reset_domain_begin(owner,
					RK_MPP_RESET_DOMAIN_POWER_DEASSERT,
					NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, domain->reset_domain_state,
			(enum rk_mpp_reset_domain_state)
			RK_MPP_RESET_DOMAIN_POWER_DEASSERT);
	KUNIT_EXPECT_PTR_EQ(test, domain->reset_domain_responsible, owner);
	KUNIT_EXPECT_EQ(test, domain->reset_domain_epoch, 0ULL);
	rk_mpp_reset_domain_finish(owner, 0);
	KUNIT_EXPECT_EQ(test, domain->reset_domain_state,
			(enum rk_mpp_reset_domain_state)
			RK_MPP_RESET_DOMAIN_IDLE);

	ret = rk_mpp_reset_domain_begin(owner,
					RK_MPP_RESET_DOMAIN_RESETTING,
					NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	epoch = domain->reset_domain_epoch;
	KUNIT_EXPECT_EQ(test, epoch, 1ULL);
	rk_mpp_reset_domain_finish(owner, -EIO);
	KUNIT_EXPECT_EQ(test, domain->reset_domain_state,
			(enum rk_mpp_reset_domain_state)
			RK_MPP_RESET_DOMAIN_FAILED);

	/* FAILED records the last outcome; it does not refuse a safe retry. */
	ret = rk_mpp_reset_domain_begin(peer,
					RK_MPP_RESET_DOMAIN_RESETTING,
					NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, domain->reset_domain_epoch, epoch + 1);
	KUNIT_EXPECT_PTR_EQ(test, domain->reset_domain_responsible, peer);
	rk_mpp_reset_domain_finish(peer, 0);

	KUNIT_EXPECT_EQ(test, rk_mpp_reset_domain_unregister_member(peer), 0);
	KUNIT_EXPECT_PTR_EQ(test, peer->reset_domain, NULL);
	KUNIT_EXPECT_EQ(test, domain->reset_domain_member_count, 1U);
	KUNIT_EXPECT_EQ(test, rk_mpp_reset_domain_unregister_member(owner), 0);
	KUNIT_EXPECT_TRUE(test, list_empty(&domain->members));
	KUNIT_EXPECT_EQ(test, domain->reset_domain_member_count, 0U);
}

static void rk_mpp_reg_builder_seal_kunit(struct kunit *test)
{
	const struct rk_mpp_reg_image *image;
	struct rk_mpp_job *job;
	u32 snapshot;

	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	job->client_type = RK_MPP_DEVICE_RKVENC;
	KUNIT_ASSERT_EQ(test,
			 rk_mpp_job_ensure_reg_bytes(job, sizeof(u32)), 0);
	job->reg_builder.image.regs[0] = 0x5a5aa5a5;
	snapshot = job->reg_builder.image.regs[0];

	image = rk_mpp_reg_builder_seal(job);
	KUNIT_ASSERT_FALSE(test, IS_ERR(image));
	KUNIT_EXPECT_PTR_EQ(test, image, &job->reg_builder.image);
	KUNIT_ASSERT_NOT_NULL(test, job->reg_result.regions[0].regs);
	KUNIT_EXPECT_EQ(test, job->reg_result.regions[0].regs[0], snapshot);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_job_ensure_reg_bytes(job, 2 * sizeof(u32)),
			-EPERM);
	KUNIT_EXPECT_EQ(test, job->reg_builder.image.regs[0], snapshot);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_reg_builder_seal(job), image);

	rk_mpp_reg_result_release(&job->reg_result);
	kfree(job->reg_builder.image.regs);
	job->reg_builder.image.regs = NULL;
}

static struct kunit_case rk_mpp_rewrite_test_cases[] = {
	KUNIT_CASE(rk_mpp_check_cmd_v1_kunit),
	KUNIT_CASE(rk_mpp_check_msg_flags_kunit),
	KUNIT_CASE(rk_mpp_get_cmd_butt_kunit),
	KUNIT_CASE(rk_mpp_msg_v1_to_request_kunit),
	KUNIT_CASE(rk_mpp_cmd_copies_payload_kunit),
	KUNIT_CASE(rk_mpp_fd_array_count_kunit),
	KUNIT_CASE(rk_mpp_set_err_ref_hack_kunit),
	KUNIT_CASE(rk_mpp_store_codec_info_kunit),
	KUNIT_CASE(rk_mpp_dma_contiguous_span_kunit),
	KUNIT_CASE(rk_mpp_clock_count_kunit),
	KUNIT_CASE(rk_mpp_mmio_size_kunit),
	KUNIT_CASE(rk_mpp_av1_reg_layout_kunit),
	KUNIT_CASE(rk_mpp_av1_lazy_regions_kunit),
	KUNIT_CASE(rk_mpp_av1_dynamic_metadata_kunit),
	KUNIT_CASE(rk_mpp_reg_builder_seal_kunit),
	KUNIT_CASE(rk_mpp_av1_post_offset_provenance_kunit),
	KUNIT_CASE(rk_mpp_av1_afbc_config_kunit),
	KUNIT_CASE(rk_mpp_av1_afbc_status_observation_kunit),
	KUNIT_CASE(rk_mpp_hw_id_kunit),
	KUNIT_CASE(rk_mpp_core_topology_kunit),
	KUNIT_CASE(rk_mpp_core_identity_kunit),
	KUNIT_CASE(rk_mpp_init_trans_table_kunit),
	KUNIT_CASE(rk_mpp_reg_offsets_kunit),
	KUNIT_CASE(rk_mpp_reg_offset_dma_bounds_kunit),
	KUNIT_CASE(rk_mpp_request_check_reg_span_kunit),
	KUNIT_CASE(rk_mpp_request_check_rkvdec_perf_span_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_ccu_timeout_threshold_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_ccu_mode_kunit),
	KUNIT_CASE(rk_mpp_job_hw_available_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_soft_ccu_program_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_hard_ccu_dma_domain_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_link_info_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_vp9_translate_validate_kunit),
	KUNIT_CASE(rk_mpp_job_write_regs_owned_words_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_link_irq_decode_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_fill_link_table_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_link_table_ownership_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_link_table_ccu_ref_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_ccu_running_list_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_ccu_job_done_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_ccu_power_transfer_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_release_power_transfer_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_ccu_relink_unfinished_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_ccu_collect_unfinished_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_ccu_descriptor_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_ccu_descriptor_core_mask_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_ccu_stop_command_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_fixed_rcb_link_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_cache_config_kunit),
	KUNIT_CASE(rk_mpp_hw_take_active_if_kunit),
	KUNIT_CASE(rk_mpp_activation_recovered_terminal_kunit),
	KUNIT_CASE(rk_mpp_activation_observed_terminal_kunit),
	KUNIT_CASE(rk_mpp_activation_ref_ownership_kunit),
	KUNIT_CASE(rk_mpp_activation_reason_arbitration_kunit),
	KUNIT_CASE(rk_mpp_activation_selected_hw_release_kunit),
	KUNIT_CASE(rk_mpp_hw_take_spurious_irq_kunit),
	KUNIT_CASE(rk_mpp_irq_register_lease_kunit),
	KUNIT_CASE(rk_mpp_hw_prepare_active_retry_kunit),
	KUNIT_CASE(rk_mpp_iommu_fault_generation_kunit),
	KUNIT_CASE(rk_mpp_timeout_target_replacement_kunit),
	KUNIT_CASE(rk_mpp_hw_abort_ccu_dependents_kunit),
	KUNIT_CASE(rk_mpp_core_counter_kunit),
	KUNIT_CASE(rk_mpp_hw_select_rotation_kunit),
	KUNIT_CASE(rk_mpp_scheduler_skips_recovery_failed_kunit),
	KUNIT_CASE(rk_mpp_scheduler_session_start_order_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_wait_bus_idle_kunit),
	KUNIT_CASE(rk_mpp_explicit_iova_affinity_kunit),
	KUNIT_CASE(rk_mpp_explicit_iova_validation_kunit),
	KUNIT_CASE(rk_mpp_iommu_fault_match_kunit),
	KUNIT_CASE(rk_mpp_iommu_hard_ccu_fault_target_kunit),
	KUNIT_CASE(rk_mpp_poll_irq_check_size_kunit),
	KUNIT_CASE(rk_mpp_poll_request_limit_kunit),
	KUNIT_CASE(rk_mpp_poll_interrupt_result_kunit),
	KUNIT_CASE(rk_mpp_batch_refused_job_kunit),
	KUNIT_CASE(rk_mpp_rkvenc_slice_mode_kunit),
	KUNIT_CASE(rk_mpp_rkvenc_slice_fifo_kunit),
	KUNIT_CASE(rk_mpp_rkvenc_bs_overflow_kunit),
	KUNIT_CASE(rk_mpp_rkvenc2_watchdog_threshold_kunit),
	KUNIT_CASE(rk_mpp_rkvenc2_dchs_remap_kunit),
	KUNIT_CASE(rk_mpp_rkvenc2_dchs_independent_cores_kunit),
	KUNIT_CASE(rk_mpp_rcb_invalid_index_kunit),
	KUNIT_CASE(rk_mpp_rcb_trusted_extent_kunit),
	KUNIT_CASE(rk_mpp_rkvdec_rcb_width_gate_kunit),
	KUNIT_CASE(rk_mpp_switch_session_status_kunit),
	KUNIT_CASE(rk_mpp_batch_server_wait_detect_kunit),
	KUNIT_CASE(rk_mpp_batch_server_wait_collect_reject_kunit),
	KUNIT_CASE(rk_mpp_collect_msg_limit_kunit),
	KUNIT_CASE(rk_mpp_batch_session_switch_split_kunit),
	KUNIT_CASE(rk_mpp_batch_session_snapshot_kunit),
	KUNIT_CASE(rk_mpp_reset_session_staged_cancel_kunit),
	KUNIT_CASE(rk_mpp_session_reinit_kunit),
	KUNIT_CASE(rk_mpp_job_queue_current_kunit),
	KUNIT_CASE(rk_mpp_job_hw_pin_kunit),
	KUNIT_CASE(rk_mpp_import_cache_identity_kunit),
	KUNIT_CASE(rk_mpp_release_fd_all_devices_kunit),
	KUNIT_CASE(rk_mpp_session_poll_nonblock_pending_kunit),
	KUNIT_CASE(rk_mpp_session_poll_irq_nonblock_last_kunit),
	KUNIT_CASE(rk_mpp_session_poll_irq_nonslice_kunit),
	KUNIT_CASE(rk_mpp_session_abort_jobs_kunit),
	KUNIT_CASE(rk_mpp_hw_abort_defers_to_frame_kunit),
	KUNIT_CASE(rk_mpp_reset_session_public_cleanup_kunit),
	KUNIT_CASE(rk_mpp_reset_session_hw_active_import_kunit),
	KUNIT_CASE(rk_mpp_file_release_public_cleanup_kunit),
	KUNIT_CASE(rk_mpp_debug_event_ring_kunit),
	KUNIT_CASE(rk_mpp_cluster_registry_kunit),
	KUNIT_CASE(rk_mpp_cluster_membership_kunit),
	KUNIT_CASE(rk_mpp_cluster_dma_recovery_kunit),
	KUNIT_CASE(rk_mpp_cluster_recovery_result_kunit),
	KUNIT_CASE(rk_mpp_cluster_reset_group_kunit),
	KUNIT_CASE(rk_mpp_reset_domain_registry_kunit),
	KUNIT_CASE(rk_mpp_reset_domain_state_kunit),
	{}
};

static struct kunit_suite rk_mpp_rewrite_test_suite = {
	.name = "rk_mpp_rewrite",
	.test_cases = rk_mpp_rewrite_test_cases,
};

kunit_test_suite(rk_mpp_rewrite_test_suite);
#endif

static int rk_mpp_job_ensure_region_bytes(struct rk_mpp_job *job,
					  u32 region_index, u32 reg_bytes)
{
	struct rk_mpp_reg_image *image = &job->reg_builder.image;
	const struct rk_mpp_reg_layout *layout =
		rk_mpp_reg_layout_for_type(job->client_type);
	struct rk_mpp_reg_region *region;
	u32 max_bytes = RK_MPP_MAX_REG_IMAGE_BYTES;
	u32 old_words;
	u32 new_words;
	size_t old_bytes;
	size_t new_bytes;
	u32 *regs;
	int ret;

	ret = rk_mpp_reg_builder_require_open(job);
	if (ret)
		return ret;

	if (region_index >= RK_MPP_MAX_REGIONS)
		return -EINVAL;
	if (layout) {
		if (region_index >= layout->region_count)
			return -EINVAL;
		max_bytes = layout->regions[region_index].size;
	} else if (region_index) {
		return -EINVAL;
	}
	if (reg_bytes > max_bytes)
		return -ENOMEM;

	region = &image->regions[region_index];
	if (reg_bytes <= region->reg_bytes)
		return 0;

	old_words = region->reg_words;
	new_words = DIV_ROUND_UP(reg_bytes, sizeof(*region->regs));
	if (new_words > max_bytes / sizeof(*region->regs))
		return -ENOMEM;

	new_bytes = (size_t)new_words * sizeof(*region->regs);
	old_bytes = (size_t)old_words * sizeof(*region->regs);

	regs = krealloc(region->regs, new_bytes, GFP_KERNEL);
	if (!regs)
		return -ENOMEM;

	if (new_bytes > old_bytes)
		memset((u8 *)regs + old_bytes, 0, new_bytes - old_bytes);

	region->regs = regs;
	region->reg_words = new_words;
	region->reg_bytes = reg_bytes;

	return 0;
}

static int rk_mpp_job_ensure_reg_bytes(struct rk_mpp_job *job, u32 reg_bytes)
{
	return rk_mpp_job_ensure_region_bytes(job, 0, reg_bytes);
}

static int
rk_mpp_job_reg_word(struct rk_mpp_job *job, u32 index, bool create, u32 **word)
{
	const struct rk_mpp_reg_layout *layout =
		rk_mpp_reg_layout_for_type(job->client_type);
	struct rk_mpp_reg_region *region;
	u32 absolute_offset;
	u32 region_offset;
	u32 region_index;
	int ret;

	*word = NULL;
	if (check_mul_overflow(index, (u32)sizeof(u32), &absolute_offset))
		return -EOVERFLOW;

	if (layout) {
		ret = rk_mpp_reg_region_for_span(layout, absolute_offset,
						 sizeof(u32), &region_index,
						 &region_offset);
		if (ret)
			return ret;
	} else {
		if (absolute_offset >= RK_MPP_MAX_REG_IMAGE_BYTES)
			return -ENOMEM;
		region_index = 0;
		region_offset = absolute_offset;
	}

	region = &job->reg_builder.image.regions[region_index];
	if (create) {
		ret = rk_mpp_job_ensure_region_bytes(job, region_index,
						     region_offset + sizeof(u32));
		if (ret)
			return ret;
	} else if (region_offset >= region->reg_bytes) {
		return 0;
	}

	*word = &region->regs[region_offset / sizeof(u32)];
	return 0;
}

static int rk_mpp_job_store_reg_write(struct rk_mpp_job *job,
				      const struct rk_mpp_job_req *job_req)
{
	const struct mpp_request *req = &job_req->req;
	struct rk_mpp_reg_region *region;
	u32 region_index;
	u32 region_offset;
	u32 reg_end;
	int ret;

	if (!req->size)
		return 0;
	if (!job_req->payload)
		return -EINVAL;

	ret = rk_mpp_job_request_reg_region(job, req, &region_index,
					    &region_offset);
	if (ret)
		return ret;

	reg_end = region_offset + req->size;
	ret = rk_mpp_job_ensure_region_bytes(job, region_index, reg_end);
	if (ret)
		return ret;

	region = &job->reg_builder.image.regions[region_index];
	memcpy((u8 *)region->regs + region_offset, job_req->payload,
	       req->size);

	return 0;
}

static int rk_mpp_job_store_reg_read(struct rk_mpp_job *job,
				     const struct mpp_request *req)
{
	struct rk_mpp_reg_image *image = &job->reg_builder.image;
	u32 region_index;
	u32 region_offset;
	u32 reg_end;
	int ret;

	ret = rk_mpp_reg_builder_require_open(job);
	if (ret)
		return ret;

	if (!req->size)
		return 0;

	if (image->read_req_count >= ARRAY_SIZE(image->read_reqs))
		return -EINVAL;

	if (rk_mpp_job_is_rkvdec_perf_read(job, req)) {
		ret = rk_mpp_request_check_rkvdec_perf_span(req);
		if (ret)
			return ret;
		image->read_reqs[image->read_req_count++] = *req;
		return 0;
	}

	ret = rk_mpp_job_request_reg_region(job, req, &region_index,
					    &region_offset);
	if (ret)
		return ret;

	reg_end = region_offset + req->size;
	ret = rk_mpp_job_ensure_region_bytes(job, region_index, reg_end);
	if (ret)
		return ret;

	image->read_reqs[image->read_req_count++] = *req;

	return 0;
}

static int rk_mpp_job_store_reg_offsets(struct rk_mpp_job *job,
					const struct rk_mpp_job_req *job_req)
{
	struct rk_mpp_reg_image *image = &job->reg_builder.image;
	const struct mpp_request *req = &job_req->req;
	u32 count;
	int ret;

	ret = rk_mpp_reg_builder_require_open(job);
	if (ret)
		return ret;

	if (!req->size)
		return 0;
	if (!job_req->payload)
		return -EINVAL;
	if (req->size % sizeof(image->offsets[0]))
		return -EINVAL;

	count = req->size / sizeof(image->offsets[0]);
	if (count > ARRAY_SIZE(image->offsets) - image->offset_count)
		return -EINVAL;

	memcpy(&image->offsets[image->offset_count], job_req->payload,
	       req->size);
	image->offset_count += count;

	return 0;
}

static int rk_mpp_job_store_rcb_info(struct rk_mpp_job *job,
				     const struct rk_mpp_job_req *job_req)
{
	struct rk_mpp_reg_image *image = &job->reg_builder.image;
	struct rk_mpp_session *session = job->session;
	const struct mpp_request *req = &job_req->req;
	u32 count;
	u32 limit;
	int ret;

	ret = rk_mpp_reg_builder_require_open(job);
	if (ret)
		return ret;

	if (!req->size)
		return 0;
	if (!job_req->payload)
		return -EINVAL;
	if (req->size % sizeof(image->rcb_descs[0]))
		return -EINVAL;

	limit = rk_mpp_session_rcb_limit(session);
	count = req->size / sizeof(image->rcb_descs[0]);
	if (count > limit)
		return -EINVAL;

	memcpy(image->rcb_descs, job_req->payload, req->size);
	image->rcb_count = count;

	mutex_lock(&session->lock);
	memcpy(session->rcb_descs, image->rcb_descs, req->size);
	session->rcb_count = count;
	mutex_unlock(&session->lock);

	return 0;
}

static int rk_mpp_job_ensure_reg_word(struct rk_mpp_job *job, u32 index)
{
	if (index >= RK_MPP_MAX_REG_IMAGE_BYTES / sizeof(u32))
		return -ENOMEM;

	return rk_mpp_job_ensure_reg_bytes(job, (index + 1) * sizeof(u32));
}

static struct rk_mpp_reg_binding *
rk_mpp_job_find_reg_binding(struct rk_mpp_job *job, u32 index)
{
	struct rk_mpp_reg_image *image = &job->reg_builder.image;
	u32 i;

	for (i = 0; i < image->binding_count; i++) {
		if (image->bindings[i].index == index)
			return &image->bindings[i];
	}

	return NULL;
}

static struct rk_mpp_kernel_reg_binding *
rk_mpp_job_find_kernel_binding(struct rk_mpp_job *job, u32 index)
{
	struct rk_mpp_reg_image *image = &job->reg_builder.image;
	u32 i;

	for (i = 0; i < image->kernel_binding_count; i++) {
		if (image->kernel_bindings[i].index == index)
			return &image->kernel_bindings[i];
	}

	return NULL;
}

static int rk_mpp_job_record_kernel_binding(struct rk_mpp_job *job, u32 index,
					    dma_addr_t iova)
{
	struct rk_mpp_reg_image *image = &job->reg_builder.image;
	struct rk_mpp_kernel_reg_binding *binding;

	binding = rk_mpp_job_find_kernel_binding(job, index);
	if (!binding) {
		if (image->kernel_binding_count >=
		    ARRAY_SIZE(image->kernel_bindings))
			return -EOVERFLOW;
		binding = &image->kernel_bindings[image->kernel_binding_count++];
		binding->index = index;
	}
	binding->iova = iova;

	return 0;
}

static int rk_mpp_job_hold_import(struct rk_mpp_job *job,
				  struct rk_mpp_import *import)
{
	struct rk_mpp_import **imports;
	u32 capacity;
	u32 i;

	for (i = 0; i < job->import_count; i++) {
		if (job->imports[i] == import) {
			rk_mpp_import_put(import);
			return 0;
		}
	}

	if (job->import_count == job->import_capacity) {
		capacity = job->import_capacity ?
			   job->import_capacity * 2 : 16;
		if (capacity < job->import_capacity) {
			rk_mpp_import_put(import);
			return -EOVERFLOW;
		}
		imports = krealloc_array(job->imports, capacity,
					 sizeof(*job->imports), GFP_KERNEL);
		if (!imports) {
			rk_mpp_import_put(import);
			return -ENOMEM;
		}
		job->imports = imports;
		job->import_capacity = capacity;
	}

	job->imports[job->import_count++] = import;

	return 0;
}

static struct rk_mpp_reg_binding *
rk_mpp_job_append_reg_binding(struct rk_mpp_job *job)
{
	struct rk_mpp_reg_image *image = &job->reg_builder.image;
	struct rk_mpp_reg_binding *bindings;
	u32 capacity;

	if (image->binding_count == image->binding_capacity) {
		capacity = image->binding_capacity ?
			   image->binding_capacity * 2 : 16;
		if (capacity < image->binding_capacity)
			return ERR_PTR(-EOVERFLOW);
		bindings = krealloc_array(image->bindings, capacity,
					  sizeof(*image->bindings), GFP_KERNEL);
		if (!bindings)
			return ERR_PTR(-ENOMEM);
		image->bindings = bindings;
		image->binding_capacity = capacity;
	}

	return &image->bindings[image->binding_count++];
}

/*
 * Name the register a rejected job died on.  Userspace drives these paths, so
 * the log is ratelimited; the debug event and its counter are always recorded.
 * KUnit builds jobs without hardware, so the device pointer may be NULL.
 */
static void rk_mpp_job_reject_reg(struct rk_mpp_job *job, u32 index, u32 offset,
				  const struct rk_mpp_import *import, int ret)
{
	struct rk_mpp_reg_image *image = &job->reg_builder.image;
	size_t size = import && import->dmabuf ? import->dmabuf->size : 0;

	if (image->fail_index < 0)
		image->fail_index = index;

	dev_err_ratelimited(job->current_activation->selected_hw ?
				job->current_activation->selected_hw->dev : NULL,
			    "reject reg %u offset %#x: %d (dma-buf size %zu)\n",
			    index, offset, ret, size);
}

static int rk_mpp_job_hold_explicit_iova(struct rk_mpp_job *job, u32 index)
{
	struct rk_mpp_reg_binding *binding;
	struct rk_mpp_kernel_reg_binding *kernel_binding;
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	struct rk_mpp_import *import;
	dma_addr_t iova;
	u32 *word;
	u32 offset;
	int ret;

	ret = rk_mpp_job_reg_word(job, index, false, &word);
	if (ret)
		return ret;
	if (!word)
		return 0;
	kernel_binding = rk_mpp_job_find_kernel_binding(job, index);
	if (kernel_binding) {
		if (*word != lower_32_bits(kernel_binding->iova)) {
			rk_mpp_job_reject_reg(job, index, 0, NULL, -ERANGE);
			return -ERANGE;
		}
		return 0;
	}
	binding = rk_mpp_job_find_reg_binding(job, index);
	if (binding) {
		ret = rk_mpp_job_iova_at_offset(job, index, binding->import,
						binding->offset, &iova);
		if (ret) {
			rk_mpp_job_reject_reg(job, index, binding->offset,
					      binding->import, ret);
			return ret;
		}
		if (*word != lower_32_bits(iova)) {
			rk_mpp_job_reject_reg(job, index, binding->offset,
					      binding->import, -ERANGE);
			return -ERANGE;
		}
		return 0;
	}
	if (!hw)
		return -ENODEV;

	iova = *word;
	mutex_lock(&job->session->explicit_map_lock);
	mutex_lock(&job->session->lock);
	import = rk_mpp_find_iova_import_locked(job->session, hw->dev, iova);
	if (import)
		refcount_inc(&import->refs);
	mutex_unlock(&job->session->lock);
	mutex_unlock(&job->session->explicit_map_lock);

	/* Zero is the hardware's conventional empty optional-address value. */
	if (!import) {
		if (!iova)
			return 0;
		rk_mpp_job_reject_reg(job, index, 0, NULL, -ERANGE);
		return -ERANGE;
	}

	if (iova < import->iova ||
	    iova - import->iova > U32_MAX) {
		rk_mpp_import_put(import);
		return -EOVERFLOW;
	}
	offset = iova - import->iova;
	ret = rk_mpp_job_hold_import(job, import);
	if (ret)
		return ret;

	binding = rk_mpp_job_append_reg_binding(job);
	if (IS_ERR(binding))
		return PTR_ERR(binding);
	binding->index = index;
	binding->offset = offset;
	binding->import = import;

	return 0;
}

static int
rk_mpp_job_validate_explicit_table(struct rk_mpp_job *job,
				   const struct rk_mpp_trans_table *table,
				   u32 base_words)
{
	u32 i;
	int ret;

	if (!table || !table->regs)
		return -EINVAL;

	for (i = 0; i < table->count; i++) {
		u32 index = table->regs[i];

		if (check_add_overflow(base_words, index, &index))
			return -EOVERFLOW;

		ret = rk_mpp_job_hold_explicit_iova(job, index);
		if (ret)
			return ret;
	}

	return 0;
}

static void rk_mpp_job_drop_reg_offsets(struct rk_mpp_job *job, u32 index)
{
	struct rk_mpp_reg_image *image = &job->reg_builder.image;
	u32 i;

	for (i = 0; i < image->offset_count; i++) {
		if (image->offsets[i].index == index)
			image->offsets[i].offset = 0;
	}
}

static int rk_mpp_job_translate_reg(struct rk_mpp_job *job, u32 index)
{
	struct rk_mpp_reg_binding *binding;
	struct rk_mpp_import *import;
	u32 *word;
	u32 embedded_offset;
	dma_addr_t iova;
	u32 raw;
	int fd;
	int ret;

	ret = rk_mpp_job_reg_word(job, index, false, &word);
	if (ret)
		return ret;
	if (!word)
		return 0;
	/* A userspace translation table may repeat an index. */
	if (rk_mpp_job_find_reg_binding(job, index))
		return 0;

	raw = *word;
	/*
	 * An empty address stays empty.  libmpp sends the reconstruction body's
	 * offset for every H.265 tile, also for a frame that writes no
	 * reconstruction and so has no buffer in that register.
	 */
	if (!raw) {
		rk_mpp_job_drop_reg_offsets(job, index);
		return 0;
	}
	if (job->flags & MPP_FLAGS_REG_NO_OFFSET) {
		if (raw > INT_MAX)
			return -EINVAL;
		fd = raw;
		embedded_offset = 0;
	} else {
		fd = raw & 0x3ff;
		embedded_offset = raw >> 10;
	}

	if (!fd)
		return 0;

	if (!job->current_activation->selected_hw)
		return -ENODEV;
	mutex_lock(&job->session->explicit_map_lock);
	import = rk_mpp_import_fd(job->session, fd, job->current_activation->selected_hw->dev,
				  job->session_seq);
	mutex_unlock(&job->session->explicit_map_lock);
	if (IS_ERR(import))
		return PTR_ERR(import);

	ret = rk_mpp_job_iova_at_offset(job, index, import, embedded_offset,
					&iova);
	if (ret) {
		rk_mpp_job_reject_reg(job, index, embedded_offset, import, ret);
		rk_mpp_import_put(import);
		return ret;
	}
	ret = rk_mpp_job_hold_import(job, import);
	if (ret)
		return ret;

	binding = rk_mpp_job_append_reg_binding(job);
	if (IS_ERR(binding))
		return PTR_ERR(binding);
	binding->index = index;
	binding->offset = embedded_offset;
	binding->import = import;
	*word = lower_32_bits(iova);

	return 0;
}

static int rk_mpp_job_translate_table(struct rk_mpp_job *job,
				      const struct rk_mpp_trans_table *table,
				      u32 base_words)
{
	u32 i;
	int ret;

	if (!table || !table->regs)
		return -EINVAL;

	for (i = 0; i < table->count; i++) {
		u32 index = table->regs[i];

		if (check_add_overflow(base_words, index, &index))
			return -EOVERFLOW;

		ret = rk_mpp_job_translate_reg(job, index);
		if (ret)
			return ret;
	}

	return 0;
}

static int rk_mpp_job_apply_reg_offsets(struct rk_mpp_job *job)
{
	struct rk_mpp_reg_image *image = &job->reg_builder.image;
	int ret;
	u32 i;

	for (i = 0; i < image->offset_count; i++) {
		struct rk_mpp_reg_binding *binding;
		dma_addr_t iova;
		u32 index = image->offsets[i].index;
		u32 *word;
		u32 offset;

		ret = rk_mpp_job_reg_word(job, index, true, &word);
		if (ret)
			return ret;

		binding = rk_mpp_job_find_reg_binding(job, index);
		if (!binding) {
			if (check_add_overflow(*word,
					       image->offsets[i].offset, &offset)) {
				rk_mpp_job_reject_reg(job, index,
						      image->offsets[i].offset,
						      NULL, -EOVERFLOW);
				return -EOVERFLOW;
			}
			*word = offset;
			continue;
		}

		if (check_add_overflow(binding->offset,
				       image->offsets[i].offset, &offset)) {
			rk_mpp_job_reject_reg(job, index,
					      image->offsets[i].offset,
					      binding->import, -EOVERFLOW);
			return -EOVERFLOW;
		}
		ret = rk_mpp_job_iova_at_offset(job, index, binding->import,
						offset, &iova);
		if (ret) {
			rk_mpp_job_reject_reg(job, index, offset,
					      binding->import, ret);
			return ret;
		}
		if (binding->import->dmabuf &&
		    offset == binding->import->dmabuf->size)
			dev_notice_once(job->current_activation->selected_hw ?
					 job->current_activation->selected_hw->dev : NULL,
					"reg %u points one past its mapping (offset %#x): libmpp before the 2026-04 bitstream-top fix does this, and it faults only if the hardware wraps\n",
					index, offset);

		binding->offset = offset;
		*word = lower_32_bits(iova);
	}

	return 0;
}

/*
 * Words addressable in a client's primary register region, or the generic
 * image ceiling when the client has no declared layout.
 */
static u32 rk_mpp_client_reg_words(u32 client_type)
{
	const struct rk_mpp_reg_layout *layout =
		rk_mpp_reg_layout_for_type(client_type);

	if (!layout || !layout->region_count)
		return RK_MPP_MAX_REG_IMAGE_BYTES / sizeof(u32);

	return layout->regions[0].size / sizeof(u32);
}

static bool rk_mpp_job_rkvdec_rcb_enabled(struct rk_mpp_job *job)
{
	u64 width;

	if (job->client_type != RK_MPP_DEVICE_RKVDEC ||
	    !job->current_activation->selected_hw->rcb_min_width)
		return true;

	width = job->codec_info[RK_MPP_DEC_INFO_WIDTH].val;

	return width >= job->current_activation->selected_hw->rcb_min_width;
}

static const struct rk_mpp_rcb_desc *
rk_mpp_hw_find_rcb_desc(const struct rk_mpp_hw *hw, u32 index)
{
	u32 i;

	for (i = 0; i < hw->rcb_count; i++) {
		if (hw->rcb_descs[i].index == index)
			return &hw->rcb_descs[i];
	}

	return NULL;
}

static int rk_mpp_job_apply_rcb_info(struct rk_mpp_job *job)
{
	struct rk_mpp_reg_image *image = &job->reg_builder.image;
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	DECLARE_BITMAP(used, RK_MPP_MAX_RCB_ELEMS) = {};
	dma_addr_t rcb_iova;
	u32 rcb_offset = 0;
	u32 i;
	int ret;

	if (!hw || !hw->rcb_size)
		return 0;

	if (!image->rcb_count)
		return 0;
	if (!rk_mpp_job_rkvdec_rcb_enabled(job))
		return 0;

	for (i = 0; i < image->rcb_count; i++) {
		const struct rk_mpp_rcb_desc *desc = &image->rcb_descs[i];
		const struct rk_mpp_rcb_desc *trusted;
		u32 max_words = rk_mpp_client_reg_words(job->client_type);
		u32 trusted_index;
		u32 next_offset;

		/*
		 * Bound against the client's own register region, not the
		 * generic image ceiling. The deeper check in
		 * rk_mpp_job_ensure_reg_word() uses the region size and returns
		 * -ENOMEM, and session->rcb_descs is sticky, so a single
		 * out-of-range descriptor otherwise killed every later job on
		 * that session. The BSP skips these (mpp_rkvdec2.c).
		 */
		trusted = rk_mpp_hw_find_rcb_desc(hw, desc->index);
		if (desc->index >= max_words || !trusted || !desc->size ||
		    desc->size > trusted->size)
			continue;
		trusted_index = trusted - hw->rcb_descs;
		if (test_bit(trusted_index, used))
			continue;
		/*
		 * The size supplied by userspace describes its expected workload, not
		 * a hardware access limit. Reserve the DT-trusted maximum so a short
		 * request cannot place the register at the end of the allocation and
		 * leave the engine free to run beyond it. Duplicate register entries
		 * are ignored rather than consuming another trusted extent.
		 */
		if (check_add_overflow(rcb_offset, trusted->size, &next_offset) ||
		    next_offset > hw->rcb_size)
			continue;
		if (check_add_overflow(hw->rcb_iova,
				       (dma_addr_t)rcb_offset, &rcb_iova))
			return -EOVERFLOW;

		ret = rk_mpp_job_ensure_reg_word(job, desc->index);
		if (ret) {
			/*
			 * Recorded here rather than at the call site: this now
			 * runs inside rk_mpp_job_translate_reg_image(), whose
			 * own failure event would otherwise absorb it.
			 */
			rk_mpp_debug_record_job(job, RK_MPP_DEBUG_RCB_FAIL, ret,
						0, image->rcb_count);
			return ret;
		}

		ret = rk_mpp_job_record_kernel_binding(job, desc->index,
						       rcb_iova);
		if (ret)
			return ret;
		image->regs[desc->index] = lower_32_bits(rcb_iova);
		__set_bit(trusted_index, used);
		rcb_offset = next_offset;
	}

	return 0;
}

static int rk_mpp_job_translate_custom_table(struct rk_mpp_job *job)
{
	struct rk_mpp_trans_table table = {
		.regs = job->trans_table,
		.count = job->trans_count,
	};

	if (table.count > ARRAY_SIZE(job->trans_table))
		return -EOVERFLOW;
	if (!table.count)
		return -ENOENT;

	return rk_mpp_job_translate_table(job, &table, 0);
}

static int rk_mpp_job_validate_explicit_custom_table(struct rk_mpp_job *job)
{
	struct rk_mpp_trans_table table = {
		.regs = job->trans_table,
		.count = job->trans_count,
	};

	if (table.count > ARRAY_SIZE(job->trans_table))
		return -EOVERFLOW;
	if (!table.count)
		return 0;

	return rk_mpp_job_validate_explicit_table(job, &table, 0);
}

static int rk_mpp_job_translate_rkvdec(struct rk_mpp_job *job)
{
	const struct rk_mpp_reg_image *image = &job->reg_builder.image;
	u32 fmt = 0;

	if (image->reg_words > RK_MPP_RKVDEC_REG_FMT)
		fmt = image->regs[RK_MPP_RKVDEC_REG_FMT] & 0x3ff;
	if (fmt >= ARRAY_SIZE(rk_mpp_rkvdec_tables))
		return -EINVAL;

	return rk_mpp_job_translate_table(job, &rk_mpp_rkvdec_tables[fmt], 0);
}

static int rk_mpp_job_translate_rkvenc(struct rk_mpp_job *job)
{
	const struct rk_mpp_reg_image *image = &job->reg_builder.image;
	u32 fmt;
	int ret;

	if (image->reg_words <= RK_MPP_RKVENC_FMT_WORD)
		return -EINVAL;

	fmt = image->regs[RK_MPP_RKVENC_FMT_WORD] & RK_MPP_RKVENC_FMT_MASK;
	if (fmt >= ARRAY_SIZE(rk_mpp_rkvenc_pic_tables))
		return -EINVAL;

	ret = rk_mpp_job_translate_table(job, &rk_mpp_rkvenc_pic_tables[fmt],
					RK_MPP_RKVENC_PIC_BASE_WORDS);
	if (ret)
		return ret;

	return rk_mpp_job_translate_table(job, &rk_mpp_rkvenc_osd_tables[fmt],
					 RK_MPP_RKVENC_OSD_BASE_WORDS);
}

static void rk_mpp_import_sync_for_device(const struct rk_mpp_import *import)
{
	size_t offset;

	/* One IOVA span over scattered pages, so clean them one by one. */
	for (offset = 0; offset < import->dmabuf->size; offset += PAGE_SIZE)
		dma_sync_single_for_device(import->dev, import->iova + offset,
					   PAGE_SIZE, DMA_TO_DEVICE);
}

/*
 * Write the CPU's view of the source frame and of the OSD bitmaps drawn over it
 * back to memory for the encoder.
 *
 * An import is mapped, and so cleaned, only when its fd is first seen, but a
 * frame pool rewrites the same few buffers for every frame.  Mainline heaps
 * are cached, and a caller that never asked for a cacheable buffer has no
 * reason to issue DMA_BUF_IOCTL_SYNC.
 */
static void rk_mpp_job_sync_rkvenc_inputs(const struct rk_mpp_job *job)
{
	const struct rk_mpp_reg_image *image = &job->reg_builder.image;
	const struct rk_mpp_import *synced = NULL;
	u32 i;

	if (job->client_type != RK_MPP_DEVICE_RKVENC)
		return;

	for (i = 0; i < image->binding_count; i++) {
		const struct rk_mpp_reg_binding *binding = &image->bindings[i];

		if ((binding->index < RK_MPP_RKVENC_SRC0_WORD ||
		     binding->index > RK_MPP_RKVENC_SRC2_WORD) &&
		    binding->index < RK_MPP_RKVENC_OSD_BASE_WORDS)
			continue;
		/* Planes, and regions, are normally offsets into one buffer. */
		if (binding->import == synced)
			continue;
		synced = binding->import;
		rk_mpp_import_sync_for_device(synced);
	}
}

static int rk_mpp_job_translate_av1(struct rk_mpp_job *job)
{
	u32 i;

	for (i = 0; i < ARRAY_SIZE(rk_mpp_av1_tables); i++) {
		const struct rk_mpp_reg_region_desc *region =
			&rk_mpp_av1_reg_layout.regions[i];
		int ret;

		ret = rk_mpp_job_translate_table(job, &rk_mpp_av1_tables[i],
						 region->abi_offset /
						 sizeof(u32));
		if (ret)
			return ret;
	}

	return 0;
}

static int rk_mpp_job_validate_explicit_rkvdec(struct rk_mpp_job *job)
{
	const struct rk_mpp_reg_image *image = &job->reg_builder.image;
	u32 fmt = 0;

	if (image->reg_words > RK_MPP_RKVDEC_REG_FMT)
		fmt = image->regs[RK_MPP_RKVDEC_REG_FMT] & 0x3ff;
	if (fmt >= ARRAY_SIZE(rk_mpp_rkvdec_tables))
		return -EINVAL;

	return rk_mpp_job_validate_explicit_table(job,
						  &rk_mpp_rkvdec_tables[fmt], 0);
}

static int rk_mpp_job_validate_explicit_rkvenc(struct rk_mpp_job *job)
{
	const struct rk_mpp_reg_image *image = &job->reg_builder.image;
	u32 fmt;
	int ret;

	if (image->reg_words <= RK_MPP_RKVENC_FMT_WORD)
		return -EINVAL;

	fmt = image->regs[RK_MPP_RKVENC_FMT_WORD] & RK_MPP_RKVENC_FMT_MASK;
	if (fmt >= ARRAY_SIZE(rk_mpp_rkvenc_pic_tables))
		return -EINVAL;

	ret = rk_mpp_job_validate_explicit_table(job,
						 &rk_mpp_rkvenc_pic_tables[fmt],
						 RK_MPP_RKVENC_PIC_BASE_WORDS);
	if (ret)
		return ret;

	return rk_mpp_job_validate_explicit_table(job,
						 &rk_mpp_rkvenc_osd_tables[fmt],
						 RK_MPP_RKVENC_OSD_BASE_WORDS);
}

static int rk_mpp_job_validate_explicit_av1(struct rk_mpp_job *job)
{
	u32 i;

	for (i = 0; i < ARRAY_SIZE(rk_mpp_av1_tables); i++) {
		const struct rk_mpp_reg_region_desc *region =
			&rk_mpp_av1_reg_layout.regions[i];
		int ret;

		ret = rk_mpp_job_validate_explicit_table(job,
							 &rk_mpp_av1_tables[i],
							 region->abi_offset /
							 sizeof(u32));
		if (ret)
			return ret;
	}

	return 0;
}

static int rk_mpp_job_validate_explicit_iovas(struct rk_mpp_job *job)
{
	int ret;

	ret = rk_mpp_job_validate_explicit_custom_table(job);
	if (ret)
		return ret;

	switch (job->client_type) {
	case RK_MPP_DEVICE_AV1DEC:
		return rk_mpp_job_validate_explicit_av1(job);
	case RK_MPP_DEVICE_RKVDEC:
		return rk_mpp_job_validate_explicit_rkvdec(job);
	case RK_MPP_DEVICE_RKVENC:
		return rk_mpp_job_validate_explicit_rkvenc(job);
	default:
		return -EINVAL;
	}
}

static bool rk_mpp_job_has_reg_image(const struct rk_mpp_job *job)
{
	const struct rk_mpp_reg_layout *layout =
		rk_mpp_reg_layout_for_type(job->client_type);
	u32 region_count = layout ? layout->region_count : 1;
	u32 i;

	for (i = 0; i < region_count; i++) {
		if (job->reg_builder.image.regions[i].reg_words)
			return true;
	}

	return false;
}

static bool rk_mpp_job_rkvenc_slice_mode(struct rk_mpp_job *job)
{
	const struct rk_mpp_reg_image *image = &job->reg_builder.image;
	u32 enc_pic;
	u32 sli_split;

	if (job->client_type != RK_MPP_DEVICE_RKVENC)
		return false;
	if (RK_MPP_RKVENC_ENC_PIC_WORD >= image->reg_words ||
	    RK_MPP_RKVENC_SLI_SPLIT_WORD >= image->reg_words)
		return false;

	enc_pic = image->regs[RK_MPP_RKVENC_ENC_PIC_WORD];
	sli_split = image->regs[RK_MPP_RKVENC_SLI_SPLIT_WORD];

	return (enc_pic & RK_MPP_RKVENC_ENC_PIC_SLEN_FIFO) &&
	       (sli_split & RK_MPP_RKVENC_SLI_SPLIT_EN);
}

/*
 * BSP rkvenc2_check_split_task() FIXUP: VEPU580 H.264 encoding is broken when
 * the external line buffer and the slice flush are enabled together, so the
 * shipped driver clears the flush bit for that combination.  Runs on the
 * job-private register image after fd-to-IOVA translation (so word 22 holds a
 * real address rather than a packed fd) and before any MMIO write.
 */
static void rk_mpp_job_rkvenc_fixup_slice_flush(struct rk_mpp_job *job)
{
	struct rk_mpp_reg_image *image = &job->reg_builder.image;

	if (rk_mpp_reg_builder_require_open(job))
		return;

	if (RK_MPP_RKVENC_EXT_LINE_BUF_WORD >= image->reg_words)
		return;
	if (!image->regs[RK_MPP_RKVENC_EXT_LINE_BUF_WORD])
		return;
	/* H.265 is unaffected by the erratum. */
	if (image->regs[RK_MPP_RKVENC_ENC_PIC_WORD] &
	    RK_MPP_RKVENC_ENC_PIC_STND)
		return;

	image->regs[RK_MPP_RKVENC_SLI_SPLIT_WORD] &=
		~RK_MPP_RKVENC_SLI_SPLIT_FLUSH;
}

static u32 rk_mpp_rkvenc_dchs_txid(u32 val)
{
	return (val & RK_MPP_RKVENC_DCHS_TXID_MASK) >>
	       RK_MPP_RKVENC_DCHS_TXID_SHIFT;
}

static u32 rk_mpp_rkvenc_dchs_rxid(u32 val)
{
	return (val & RK_MPP_RKVENC_DCHS_RXID_MASK) >>
	       RK_MPP_RKVENC_DCHS_RXID_SHIFT;
}

static u32 rk_mpp_rkvenc_dchs_set_txid(u32 val, u32 id)
{
	val &= ~RK_MPP_RKVENC_DCHS_TXID_MASK;
	val |= (id << RK_MPP_RKVENC_DCHS_TXID_SHIFT) &
	       RK_MPP_RKVENC_DCHS_TXID_MASK;

	return val;
}

static u32 rk_mpp_rkvenc_dchs_set_rxid(u32 val, u32 id)
{
	val &= ~RK_MPP_RKVENC_DCHS_RXID_MASK;
	val |= (id << RK_MPP_RKVENC_DCHS_RXID_SHIFT) &
	       RK_MPP_RKVENC_DCHS_RXID_MASK;

	return val;
}

static int rk_mpp_rkvenc_dchs_find_id(u32 valid)
{
	u32 id;

	for (id = 0; id < RK_MPP_RKVENC_MAX_DCHS_ID; id++) {
		if (valid & BIT(id))
			return id;
	}

	return -ENOSPC;
}

/*
 * Returns the mutex it took, or NULL when @job needs no DCHS serialization.
 * Most holders complete the job before unlocking, and completion can drop
 * the last job reference: once RK_MPP_JOB_DONE is published a poll, session
 * reset or close releases the session-list reference without taking any lock
 * held here, leaving the completing claim's put as the final one.  Unlock
 * through the returned pointer, which lives in the service, never through
 * @job.
 */
static struct mutex *rk_mpp_rkvenc2_dchs_lifecycle_lock(struct rk_mpp_job *job)
{
	struct rk_mpp_service *srv;

	if (job->client_type != RK_MPP_DEVICE_RKVENC || !job->current_activation->selected_hw ||
	    !job->current_activation->selected_hw->ccu_node)
		return NULL;

	srv = job->session->srv;
	mutex_lock(&srv->rkvenc_dchs_lifecycle_lock);

	return &srv->rkvenc_dchs_lifecycle_lock;
}

static void rk_mpp_rkvenc2_dchs_lifecycle_unlock(struct mutex *lock)
{
	if (lock)
		mutex_unlock(lock);
}

static int rk_mpp_rkvenc2_dchs_patch(struct rk_mpp_job *job)
{
	const struct rk_mpp_reg_image *image = rk_mpp_job_sealed_image(job);
	struct rk_mpp_service *srv = job->session->srv;
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	struct rk_mpp_rkvenc_dchs_entry *entry;
	unsigned long flags;
	u32 id_valid = GENMASK(RK_MPP_RKVENC_MAX_DCHS_ID - 1, 0);
	u32 low;
	u32 patched;
	u32 core_id;
	u32 txid_orig;
	u32 rxid_orig;
	int txid_map;
	int rxid_map = -1;
	bool rxe_map;
	u32 i;

	if (IS_ERR(image))
		return PTR_ERR(image);
	if (job->client_type != RK_MPP_DEVICE_RKVENC || !hw)
		return 0;
	if (image->reg_words <= RK_MPP_RKVENC_DCHS_WORD)
		return 0;

	low = image->regs[RK_MPP_RKVENC_DCHS_WORD] | RK_MPP_RKVENC_DCHS_TXE;
	rk_mpp_job_resources(job)->rkvenc_dchs_value = low;
	rk_mpp_job_resources(job)->rkvenc_dchs_override_valid = true;

	if (!hw->ccu_node)
		return 0;

	lockdep_assert_held(&srv->rkvenc_dchs_lifecycle_lock);

	core_id = hw->core_id;
	if (core_id >= RK_MPP_RKVENC_MAX_DCHS_CORES) {
		dev_err_ratelimited(hw->dev,
				    "reject DCHS core %u: %d (max %u)\n",
				    core_id, -EINVAL,
				    RK_MPP_RKVENC_MAX_DCHS_CORES);
		return -EINVAL;
	}

	txid_orig = rk_mpp_rkvenc_dchs_txid(low);
	rxid_orig = rk_mpp_rkvenc_dchs_rxid(low);
	rxe_map = low & RK_MPP_RKVENC_DCHS_RXE;

	spin_lock_irqsave(&srv->rkvenc_dchs_lock, flags);

	entry = &srv->rkvenc_dchs[core_id];
	if (entry->job) {
		u32 owner_job = entry->job->id;
		u32 owner_session = upper_32_bits(entry->val);

		spin_unlock_irqrestore(&srv->rkvenc_dchs_lock, flags);
		dev_err_ratelimited(hw->dev,
				    "reject DCHS core %u: %d (held by job %u session %u)\n",
				    core_id, -EBUSY, owner_job, owner_session);
		return -EBUSY;
	}

	for (i = 0; i < RK_MPP_RKVENC_MAX_DCHS_CORES; i++) {
		u32 busy = lower_32_bits(srv->rkvenc_dchs[i].val);

		if (!srv->rkvenc_dchs[i].job)
			continue;

		id_valid &= ~BIT(rk_mpp_rkvenc_dchs_txid(busy));
		if (busy & RK_MPP_RKVENC_DCHS_RXE)
			id_valid &= ~BIT(rk_mpp_rkvenc_dchs_rxid(busy));
	}

	if (low & RK_MPP_RKVENC_DCHS_RXE) {
		for (i = 0; i < RK_MPP_RKVENC_MAX_DCHS_CORES; i++) {
			struct rk_mpp_rkvenc_dchs_entry *busy_entry =
				&srv->rkvenc_dchs[i];
			u32 busy = lower_32_bits(busy_entry->val);

			if (!busy_entry->job || i == core_id)
				continue;
			if ((u32)(busy_entry->val >> 32) != job->session->id)
				continue;
			if (rxid_orig != busy_entry->txid_orig)
				continue;

			rxid_map = rk_mpp_rkvenc_dchs_txid(busy);
			break;
		}
	}

	txid_map = rk_mpp_rkvenc_dchs_find_id(id_valid);
	if (txid_map < 0) {
		spin_unlock_irqrestore(&srv->rkvenc_dchs_lock, flags);
		dev_err_ratelimited(hw->dev,
				    "reject DCHS tx id for job %u session %u: %d (free id mask %#x)\n",
				    job->id, job->session->id, txid_map,
				    id_valid);
		return txid_map;
	}

	id_valid &= ~BIT(txid_map);

	if (rxid_map < 0)
		rxe_map = false;

	patched = rk_mpp_rkvenc_dchs_set_txid(low, txid_map);
	patched = rk_mpp_rkvenc_dchs_set_rxid(patched,
					       rxid_map >= 0 ? rxid_map : 0);
	if (rxe_map)
		patched |= RK_MPP_RKVENC_DCHS_RXE;
	else
		patched &= ~RK_MPP_RKVENC_DCHS_RXE;

	entry->job = job;
	entry->val = ((u64)job->session->id << 32) | patched;
	entry->txid_orig = txid_orig;
	entry->rxid_orig = rxid_orig;
	rk_mpp_job_resources(job)->rkvenc_dchs_core_id = core_id;
	rk_mpp_job_resources(job)->rkvenc_dchs_active = true;
	rk_mpp_job_resources(job)->rkvenc_dchs_value = patched;

	spin_unlock_irqrestore(&srv->rkvenc_dchs_lock, flags);

	return 0;
}

static void rk_mpp_rkvenc2_dchs_release(struct rk_mpp_job *job)
{
	struct rk_mpp_service *srv = job->session->srv;
	unsigned long flags;
	u32 core_id = rk_mpp_job_resources(job)->rkvenc_dchs_core_id;

	if (rk_mpp_job_resources(job)->rkvenc_dchs_active)
		lockdep_assert_held(&srv->rkvenc_dchs_lifecycle_lock);

	spin_lock_irqsave(&srv->rkvenc_dchs_lock, flags);
	if (rk_mpp_job_resources(job)->rkvenc_dchs_active) {
		if (core_id < RK_MPP_RKVENC_MAX_DCHS_CORES &&
		    srv->rkvenc_dchs[core_id].job == job)
			memset(&srv->rkvenc_dchs[core_id], 0,
			       sizeof(srv->rkvenc_dchs[core_id]));
		rk_mpp_job_resources(job)->rkvenc_dchs_active = false;
	}
	rk_mpp_job_resources(job)->rkvenc_dchs_override_valid = false;
	rk_mpp_job_resources(job)->rkvenc_dchs_value = 0;
	spin_unlock_irqrestore(&srv->rkvenc_dchs_lock, flags);
}

static int rk_mpp_job_translate_reg_image(struct rk_mpp_job *job)
{
	struct rk_mpp_reg_image *image = &job->reg_builder.image;
	int ret = 0;

	ret = rk_mpp_reg_builder_require_open(job);
	if (ret)
		return ret;

	if (image->translated)
		return 0;
	if (!rk_mpp_job_has_reg_image(job) && !image->offset_count &&
	    !image->rcb_count)
		return 0;

	image->fail_index = -1;

	if (job->flags & MPP_FLAGS_REG_FD_NO_TRANS) {
		/*
		 * SET_REG_ADDR_OFFSET is part of the register-image contract, not
		 * an fd-translation side effect. Apply it to caller-supplied IOVAs
		 * too, then validate the final addresses against retained imports.
		 * The forward port silently skipped these offsets in NO_TRANS mode.
		 */
		ret = rk_mpp_job_apply_reg_offsets(job);
		if (ret)
			return ret;
		ret = rk_mpp_job_apply_rcb_info(job);
		if (ret)
			return ret;
		ret = rk_mpp_job_validate_explicit_iovas(job);
		if (!ret)
			image->translated = true;
		return ret;
	}

	if (rk_mpp_job_has_reg_image(job)) {
		ret = rk_mpp_job_translate_custom_table(job);
		if (ret != -ENOENT && ret)
			return ret;

		switch (job->client_type) {
		case RK_MPP_DEVICE_AV1DEC:
			ret = rk_mpp_job_translate_av1(job);
			break;
		case RK_MPP_DEVICE_RKVDEC:
			ret = rk_mpp_job_translate_rkvdec(job);
			break;
		case RK_MPP_DEVICE_RKVENC:
			ret = rk_mpp_job_translate_rkvenc(job);
			break;
		default:
			ret = -EINVAL;
			break;
		}
		if (ret)
			return ret;
	}

	ret = rk_mpp_job_apply_reg_offsets(job);
	if (ret)
		return ret;

	/*
	 * RCB has to land before the revalidation below, not after this whole
	 * function. It is the only writer of image->regs[] whose index comes
	 * from userspace, so running it afterwards left it able to rewrite any
	 * word the revalidation had just approved -- including the format
	 * selector that chooses which address table gets validated.
	 */
	ret = rk_mpp_job_apply_rcb_info(job);
	if (ret)
		return ret;

	/*
	 * Offsets are applied after fd translation for BSP ABI compatibility.
	 * Revalidate the final address-table values so an optional zero fd plus
	 * a later offset cannot become an unretained literal DMA address.
	 */
	if (rk_mpp_job_has_reg_image(job)) {
		ret = rk_mpp_job_validate_explicit_iovas(job);
		if (ret)
			return ret;
	}

	image->translated = true;

	return 0;
}

static bool
rk_mpp_activation_selectable_locked(struct rk_mpp_job *job,
				    struct rk_mpp_activation *activation)
{
	lockdep_assert_held(&job->session->lock);

	return job->state == RK_MPP_JOB_STAGED && activation &&
	       activation == READ_ONCE(job->current_activation) &&
	       activation->job == job && !list_empty(&activation->job_link) &&
	       activation->slot_state == RK_MPP_ACTIVATION_UNINSTALLED &&
	       activation->transition_reason == RK_MPP_TRANSITION_NONE &&
	       !activation->generation && !activation->watchdog_deadline &&
	       !activation->watchdog_deadline_valid &&
	       rk_mpp_activation_closure_pristine(activation);
}

static int rk_mpp_job_select_hw(struct rk_mpp_job *job)
{
	struct rk_mpp_session *session = job->session;
	struct rk_mpp_activation *activation;
	struct rk_mpp_hw *selected = NULL;
	struct device *map_dev = NULL;
	bool already_selected = false;
	bool explicit_iova = job->flags & MPP_FLAGS_REG_FD_NO_TRANS;
	int ret = 0;

	mutex_lock(&session->lock);
	activation = READ_ONCE(job->current_activation);
	if (!rk_mpp_activation_selectable_locked(job, activation))
		ret = -EINVAL;
	else if (activation->selected_hw)
		already_selected = true;
	mutex_unlock(&session->lock);
	if (ret || already_selected)
		return ret;

	if (explicit_iova) {
		mutex_lock(&session->explicit_map_lock);
		map_dev = rk_mpp_session_get_explicit_map_dev(session);
		if (map_dev)
			selected = rk_mpp_hw_get_for_map(session, map_dev);
		put_device(map_dev);
		mutex_unlock(&session->explicit_map_lock);
	} else {
		selected = rk_mpp_hw_get_for_session(session, true);
	}
	if (!selected)
		return -ENODEV;

	mutex_lock(&session->lock);
	if (!rk_mpp_activation_selectable_locked(job, activation)) {
		ret = -ECANCELED;
	} else if (activation->selected_hw) {
		ret = 0;
	} else {
		activation->selected_hw = selected;
		selected = NULL;
	}
	mutex_unlock(&session->lock);
	rk_mpp_hw_put(selected);

	return ret;
}

/* Caller serializes hardware availability with srv->hw_lock. */
static int rk_mpp_job_queue_current_locked(struct rk_mpp_job *job)
{
	struct rk_mpp_service *srv = job->session->srv;
	struct rk_mpp_session *session = job->session;
	int ret = 0;

	mutex_lock(&session->lock);
	if (!job->session_initialized) {
		ret = -EINVAL;
		goto unlock_session;
	}
	if (job->session_seq != session->state_seq) {
		ret = -ECANCELED;
		goto unlock_session;
	}

	job->id = ++session->next_job_id;
	job->state = RK_MPP_JOB_ACTIVE;
	job->result = -EINPROGRESS;
	rk_mpp_job_get(job);
	list_add_tail(&job->session_link, &session->active_jobs);
	session->active_job_count++;

	rk_mpp_job_get(job);
	job->queued_ns = ktime_get_mono_fast_ns();
	mutex_lock(&srv->sched_lock);
	list_add_tail(&job->sched_link, &srv->queued_jobs);
	atomic_inc(&job->current_activation->selected_hw->queued_job_count);
	atomic_inc(&srv->queued_job_count);
	rk_mpp_count_scheduled_core(job);
	mutex_unlock(&srv->sched_lock);

unlock_session:
	mutex_unlock(&session->lock);

	if (!ret)
		atomic_inc(&srv->submitted_job_count);
	return ret;
}

static int rk_mpp_job_submit(struct rk_mpp_job *job)
{
	struct rk_mpp_service *srv = job->session->srv;
	const struct rk_mpp_backend_ops *ops;
	const struct rk_mpp_reg_image *image;
	int ret = 0;

	if (!job->current_activation->selected_hw)
		return -ENODEV;

	ops = job->current_activation->selected_hw->match->ops;
	if (!ops || !ops->submit)
		return -EOPNOTSUPP;
	job->rkvenc_slice_mode = rk_mpp_job_rkvenc_slice_mode(job);
	if (job->rkvenc_slice_mode)
		rk_mpp_job_rkvenc_fixup_slice_flush(job);
	rk_mpp_rkvdec2_prepare_ccu_regs(job);
	image = rk_mpp_reg_builder_seal(job);
	if (IS_ERR(image))
		return PTR_ERR(image);
	if (ops->validate) {
		ret = ops->validate(job, image);

		if (ret)
			return ret;
	}

	/*
	 * Serialize admission with core/CCU removal.  Once this check passes,
	 * removal cannot mark either endpoint offline until the queued job is
	 * visible to its abort sweep.
	 */
	mutex_lock(&srv->hw_lock);
	if (!rk_mpp_job_hw_available_locked(srv, job)) {
		ret = -ENODEV;
		goto unlock_hw;
	}

	ret = rk_mpp_job_queue_current_locked(job);
	mutex_unlock(&srv->hw_lock);
	if (ret)
		return ret;
	rk_mpp_debug_record_job(job, RK_MPP_DEBUG_QUEUED, 0, 0,
				atomic_read(&srv->queued_job_count));

	schedule_work(&srv->sched_work);

	return 0;
unlock_hw:
	mutex_unlock(&srv->hw_lock);
	return ret;
}

static int rk_mpp_job_materialize_request(struct rk_mpp_job *job,
					  const struct rk_mpp_job_req *job_req)
{
	int ret = rk_mpp_reg_builder_require_open(job);

	if (ret)
		return ret;
	switch (job_req->req.cmd) {
	case MPP_CMD_SET_REG_WRITE:
		return rk_mpp_job_store_reg_write(job, job_req);
	case MPP_CMD_SET_REG_READ:
		return rk_mpp_job_store_reg_read(job, &job_req->req);
	case MPP_CMD_SET_REG_ADDR_OFFSET:
		return rk_mpp_job_store_reg_offsets(job, job_req);
	case MPP_CMD_SET_RCB_INFO:
		return rk_mpp_job_store_rcb_info(job, job_req);
	default:
		return 0;
	}
}

static int rk_mpp_job_copy_readback(struct rk_mpp_job *job)
{
	const struct rk_mpp_reg_image *image = rk_mpp_job_sealed_image(job);
	u32 i;

	if (IS_ERR(image))
		return PTR_ERR(image);

	for (i = 0; i < image->read_req_count; i++) {
		const struct mpp_request *req = &image->read_reqs[i];
		const struct rk_mpp_reg_region *region;
		u32 region_index;
		u32 region_offset;
		int ret;

		if (rk_mpp_job_is_rkvdec_perf_read(job, req)) {
			u32 offset = req->offset - RK_MPP_RKVDEC_PERF_SEL_OFFSET;

			if (rk_mpp_request_check_rkvdec_perf_span(req))
				return -EINVAL;
			if (copy_to_user(req->data,
					 (u8 *)job->reg_result.rkvdec_perf_sel +
					 offset,
					 req->size))
				return -EFAULT;
			continue;
		}

		ret = rk_mpp_job_request_reg_region(job, req, &region_index,
						    &region_offset);
		if (ret)
			return ret;
		region = &job->reg_result.regions[region_index];
		if (region_offset > region->reg_bytes ||
		    req->size > region->reg_bytes - region_offset)
			return -EINVAL;
		if (copy_to_user(req->data, (u8 *)region->regs + region_offset,
				 req->size))
			return -EFAULT;
	}

	return 0;
}

static void rk_mpp_job_get(struct rk_mpp_job *job)
{
	refcount_inc(&job->refs);
}

static void rk_mpp_job_release_activation_storage(struct rk_mpp_job *job)
{
	struct rk_mpp_activation *activation, *tmp;

	list_for_each_entry(activation, &job->activations, job_link) {
		if (WARN_ON_ONCE(!rk_mpp_activation_refs_released(activation)))
			return;
	}
	WRITE_ONCE(job->current_activation, NULL);
	list_for_each_entry_safe(activation, tmp, &job->activations,
				 job_link) {
		if (WARN_ON_ONCE(!refcount_dec_and_test(&activation->refs)))
			return;
		list_del_init(&activation->job_link);
		if (activation != &job->activation_storage)
			kfree(activation);
	}
}

static void rk_mpp_job_release(struct rk_mpp_job *job)
{
	u32 i;

	if (WARN_ON_ONCE(!rk_mpp_dispatch_lease_released(job)))
		return;
	if (WARN_ON_ONCE(!rk_mpp_job_activation_storage_released(job)))
		return;
	if (WARN_ON_ONCE(!rk_mpp_job_activation_hardware_released(job)))
		return;

	for (i = 0; i < job->req_cnt; i++)
		kfree(job->reqs[i].payload);
	for (i = 0; i < job->import_count; i++)
		rk_mpp_import_put(job->imports[i]);
	WARN_ON_ONCE(rk_mpp_rkvdec2_job_has_live_leases(job));
	rk_mpp_rkvdec2_release_link_table(job);
	rk_mpp_job_release_activation_storage(job);
	for (i = 0; i < RK_MPP_MAX_REGIONS; i++)
		kfree(job->reg_builder.image.regions[i].regs);
	rk_mpp_reg_result_release(&job->reg_result);
	kfree(job->reg_builder.image.bindings);
	kfree(job->imports);
	rk_mpp_session_put(job->session);
	kfree(job);
}

static void rk_mpp_job_put(struct rk_mpp_job *job)
{
	if (job && refcount_dec_and_test(&job->refs))
		rk_mpp_job_release(job);
}

static bool
rk_mpp_activation_ref_empty(const struct rk_mpp_activation_ref *ref)
{
	return ref && !ref->activation && !ref->generation;
}

static bool
rk_mpp_activation_ref_valid(const struct rk_mpp_activation_ref *ref)
{
	return ref && ref->activation && ref->generation &&
	       ref->activation->job;
}

static bool
rk_mpp_activation_ref_get(struct rk_mpp_activation_ref *ref,
			  struct rk_mpp_activation *activation)
{
	struct rk_mpp_job *job;

	if (!rk_mpp_activation_ref_empty(ref) || !activation ||
	    !activation->generation)
		return false;
	job = activation->job;
	if (!job || !refcount_inc_not_zero(&activation->refs))
		return false;
	rk_mpp_job_get(job);
	ref->activation = activation;
	ref->generation = activation->generation;

	return true;
}

static bool
rk_mpp_activation_ref_clone(struct rk_mpp_activation_ref *dst,
			    const struct rk_mpp_activation_ref *src)
{
	struct rk_mpp_activation *activation;
	struct rk_mpp_job *job;

	if (!rk_mpp_activation_ref_empty(dst) ||
	    !rk_mpp_activation_ref_valid(src))
		return false;
	activation = src->activation;
	job = activation->job;
	if (src->generation != activation->generation ||
	    !refcount_inc_not_zero(&activation->refs))
		return false;
	rk_mpp_job_get(job);
	*dst = *src;

	return true;
}

static bool
rk_mpp_activation_ref_move(struct rk_mpp_activation_ref *dst,
			   struct rk_mpp_activation_ref *src)
{
	if (!rk_mpp_activation_ref_empty(dst) ||
	    !rk_mpp_activation_ref_valid(src))
		return false;
	*dst = *src;
	memset(src, 0, sizeof(*src));

	return true;
}

/*
 * Dropping a reference never frees the activation: every attempt stays on its
 * job's list until the job is released, so the paired job reference dropped
 * last here is what keeps it alive.
 */
static bool rk_mpp_activation_ref_put(struct rk_mpp_activation_ref *ref)
{
	struct rk_mpp_activation *activation;
	struct rk_mpp_job *job;

	if (!rk_mpp_activation_ref_valid(ref))
		return false;
	activation = ref->activation;
	job = activation->job;
	WARN_ON_ONCE(ref->generation != activation->generation);
	if (refcount_read(&activation->refs) <= 1)
		return false;
	if (WARN_ON_ONCE(!refcount_dec_not_one(&activation->refs)))
		return false;
	memset(ref, 0, sizeof(*ref));
	rk_mpp_job_put(job);

	return true;
}

static bool
rk_mpp_activation_refs_released(const struct rk_mpp_activation *activation)
{
	return activation && refcount_read(&activation->refs) == 1;
}

static struct rk_mpp_hw *rk_mpp_job_get_hw(struct rk_mpp_job *job)
{
	struct rk_mpp_session *session = job->session;
	struct rk_mpp_hw *hw;

	mutex_lock(&session->lock);
	hw = job->current_activation->selected_hw;
	rk_mpp_hw_get(hw);
	mutex_unlock(&session->lock);

	return hw;
}

static bool
rk_mpp_activation_selected_hw_releasable_locked(struct rk_mpp_activation *activation,
						struct rk_mpp_hw *expected_hw)
{
	struct rk_mpp_job *job = activation ? activation->job : NULL;
	struct rk_mpp_activation *selected_activation;
	struct rk_mpp_hw *selected;

	if (!job)
		return false;
	lockdep_assert_held(&job->session->lock);
	if (list_empty(&activation->job_link))
		return false;
	selected_activation = READ_ONCE(job->current_activation);
	selected = activation->selected_hw;
	if (expected_hw && selected != expected_hw)
		return false;

	if (activation == selected_activation) {
		if (activation->slot_state == RK_MPP_ACTIVATION_UNINSTALLED)
			return activation->transition_reason ==
				       RK_MPP_TRANSITION_NONE &&
			       !activation->generation &&
			       !activation->watchdog_deadline &&
			       !activation->watchdog_deadline_valid &&
			       rk_mpp_activation_closure_pristine(activation);
		return activation->slot_state == RK_MPP_ACTIVATION_RETIRED &&
		       rk_mpp_activation_retirement_released(activation);
	}

	if (activation->slot_state != RK_MPP_ACTIVATION_SUPERSEDED ||
	    !rk_mpp_activation_retirement_released(activation) ||
	    !selected_activation || selected_activation->job != job ||
	    list_empty(&selected_activation->job_link) ||
	    selected_activation->slot_state != RK_MPP_ACTIVATION_SLOTTED ||
	    selected_activation->transition_reason != RK_MPP_TRANSITION_NONE ||
	    selected_activation->generation <= activation->generation ||
	    !selected_activation->selected_hw)
		return false;
	if (selected && selected_activation->selected_hw != selected)
		return false;

	return true;
}

static bool
rk_mpp_activation_take_selected_hw_locked(struct rk_mpp_activation *activation,
					  struct rk_mpp_hw *expected_hw,
					  struct rk_mpp_hw **selected_hw)
{
	if (!selected_hw)
		return false;
	*selected_hw = NULL;
	if (!rk_mpp_activation_selected_hw_releasable_locked(activation,
							     expected_hw))
		return false;
	if (!activation->selected_hw)
		return !expected_hw;
	*selected_hw = xchg(&activation->selected_hw, NULL);

	return true;
}

static bool
rk_mpp_activation_release_selected_hw(struct rk_mpp_activation *activation)
{
	struct rk_mpp_job *job = activation ? activation->job : NULL;
	struct rk_mpp_hw *hw;
	bool released;

	if (!job)
		return false;
	mutex_lock(&job->session->lock);
	released = rk_mpp_activation_take_selected_hw_locked(activation, NULL,
							     &hw);
	mutex_unlock(&job->session->lock);
	if (released && hw)
		rk_mpp_hw_put(hw);

	return released;
}

static bool rk_mpp_job_serializes_session(const struct rk_mpp_job *job)
{
	return job->client_type == RK_MPP_DEVICE_RKVDEC;
}

static bool rk_mpp_dispatch_lease_released(const struct rk_mpp_job *job)
{
	struct rk_mpp_session *session = job->session;
	struct rk_mpp_activation *activation;
	bool released;

	mutex_lock(&session->srv->sched_lock);
	released = true;
	list_for_each_entry(activation, &job->activations, job_link) {
		if (session->rkvdec_dispatch_owner != activation)
			continue;
		released = false;
		break;
	}
	mutex_unlock(&session->srv->sched_lock);

	return released;
}

/*
 * The RKVDEC dispatch lease serializes hardware retirement per session.
 * sched_lock remains the lease-state lock.  The session points directly to
 * the exact activation that owns the token, so there is no second job-side
 * boolean to drift.  The lease acquires no reference; existing job references
 * in the scheduler, active slot, and terminal paths retain the containing job
 * until release.
 */
static bool
rk_mpp_dispatch_lease_active_locked(const struct rk_mpp_session *session)
{
	lockdep_assert_held(&session->srv->sched_lock);

	return !!session->rkvdec_dispatch_owner;
}

static bool
rk_mpp_dispatch_lease_owned_locked(const struct rk_mpp_job *job)
{
	lockdep_assert_held(&job->session->srv->sched_lock);

	return job->session->rkvdec_dispatch_owner == job->current_activation;
}

static void rk_mpp_dispatch_lease_acquire_locked(struct rk_mpp_job *job)
{
	struct rk_mpp_session *session = job->session;

	lockdep_assert_held(&session->srv->sched_lock);
	WARN_ON_ONCE(rk_mpp_dispatch_lease_active_locked(session));
	WARN_ON_ONCE(rk_mpp_dispatch_lease_owned_locked(job));
	session->rkvdec_dispatch_owner = job->current_activation;
}

static void rk_mpp_dispatch_lease_release_locked(struct rk_mpp_job *job)
{
	struct rk_mpp_session *session = job->session;

	lockdep_assert_held(&session->srv->sched_lock);
	if (!rk_mpp_dispatch_lease_owned_locked(job))
		return;

	WARN_ON_ONCE(!rk_mpp_dispatch_lease_active_locked(session));
	session->rkvdec_dispatch_owner = NULL;
}

static bool
rk_mpp_dispatch_lease_transfer_locked(struct rk_mpp_job *job,
				      struct rk_mpp_activation *old,
				      struct rk_mpp_activation *successor)
{
	struct rk_mpp_session *session = job->session;

	lockdep_assert_held(&session->srv->sched_lock);
	if (!old || !successor || old->job != job || successor->job != job ||
	    session->rkvdec_dispatch_owner != old)
		return false;
	session->rkvdec_dispatch_owner = successor;

	return true;
}

static void rk_mpp_scheduler_release_session(struct rk_mpp_job *job)
{
	struct rk_mpp_session *session = job->session;
	struct rk_mpp_service *srv = session->srv;

	mutex_lock(&srv->sched_lock);
	rk_mpp_dispatch_lease_release_locked(job);
	mutex_unlock(&srv->sched_lock);
}

static void rk_mpp_batch_release_jobs(struct rk_mpp_batch_state *batch)
{
	struct rk_mpp_job *job, *tmp;

	list_for_each_entry_safe(job, tmp, &batch->jobs, link) {
		list_del(&job->link);
		rk_mpp_job_put(job);
	}
	batch->cur_job = NULL;
}

static void rk_mpp_batch_cancel_session_jobs(struct rk_mpp_batch_state *batch,
					     struct rk_mpp_session *session)
{
	struct rk_mpp_job *job, *tmp;

	if (!batch)
		return;

	list_for_each_entry_safe(job, tmp, &batch->jobs, link) {
		if (job->session != session)
			continue;
		if (batch->cur_job == job)
			batch->cur_job = NULL;
		list_del_init(&job->link);
		rk_mpp_job_put(job);
	}
}

static struct rk_mpp_job *
rk_mpp_batch_get_job(struct rk_mpp_batch_state *batch,
		     struct rk_mpp_session *session)
{
	struct rk_mpp_job *job = batch->cur_job;

	if (job && job->session == session)
		return job;

	job = kzalloc(sizeof(*job), GFP_KERNEL);
	if (!job)
		return ERR_PTR(-ENOMEM);

	job->session = session;
	rk_mpp_activation_init(job);
	job->state = RK_MPP_JOB_STAGED;
	/* Zero is a valid register index, so "none" cannot be the kzalloc value. */
	job->reg_builder.image.fail_index = -1;
	refcount_set(&job->refs, 1);
	mutex_lock(&session->lock);
	job->session_seq = session->state_seq;
	job->client_type = session->client_type;
	job->session_initialized = session->initialized;
	job->trans_count = session->trans_count;
	memcpy(job->trans_table, session->trans_table,
	       job->trans_count * sizeof(job->trans_table[0]));
	job->reg_builder.image.rcb_count = session->rcb_count;
	memcpy(job->reg_builder.image.rcb_descs, session->rcb_descs,
	       job->reg_builder.image.rcb_count * sizeof(job->reg_builder.image.rcb_descs[0]));
	memcpy(job->codec_info, session->codec_info,
	       sizeof(job->codec_info));
	mutex_unlock(&session->lock);
	spin_lock_init(&job->rkvenc_slice_lock);
	INIT_KFIFO(job->rkvenc_slice_fifo);
	rk_mpp_session_get(session);
	INIT_LIST_HEAD(&job->link);
	INIT_LIST_HEAD(&job->session_link);
	INIT_LIST_HEAD(&job->sched_link);
	INIT_LIST_HEAD(&job->abort_link);
	INIT_LIST_HEAD(&job->rkvdec_ccu_node);
	list_add_tail(&job->link, &batch->jobs);
	batch->cur_job = job;

	return job;
}

static void rk_mpp_job_publish_outcome_locked(struct rk_mpp_job *job,
					      int result)
{
	lockdep_assert_held(&job->session->lock);

	job->result = result;
	job->state = RK_MPP_JOB_DONE;
}

static void rk_mpp_job_publish_outcome(struct rk_mpp_job *job, int result)
{
	struct rk_mpp_session *session = job->session;

	mutex_lock(&session->lock);
	rk_mpp_job_publish_outcome_locked(job, result);
	mutex_unlock(&session->lock);
}

static bool
rk_mpp_job_note_terminal_reason_locked(struct rk_mpp_job *job,
				       enum rk_mpp_activation_transition_reason reason,
				       int result)
{
	struct rk_mpp_activation *activation =
		READ_ONCE(job->current_activation);
	struct rk_mpp_hw *hw;
	unsigned long flags;
	bool noted;

	lockdep_assert_held(&job->session->lock);
	if (!activation || activation->job != job)
		return false;
	hw = activation->selected_hw;
	if (!hw)
		return rk_mpp_activation_note_reason(activation, reason, true,
						     result);
	spin_lock_irqsave(&hw->lock, flags);
	noted = rk_mpp_activation_note_reason(activation, reason, true, result);
	spin_unlock_irqrestore(&hw->lock, flags);

	return noted;
}

/*
 * True once a completer has fixed this job's result.  DONE is published only
 * after that completer has drained the activation, so a job can be finalized
 * and not yet DONE.  It then has nothing left to cancel and accepts no
 * further terminal reason.
 */
static bool rk_mpp_job_outcome_finalized_locked(struct rk_mpp_job *job)
{
	struct rk_mpp_activation *activation =
		READ_ONCE(job->current_activation);

	lockdep_assert_held(&job->session->lock);

	return activation && activation->job == job &&
	       activation->outcome_finalized;
}

static bool
rk_mpp_activation_finalize_result(struct rk_mpp_job *job, int result,
				  int *final_result)
{
	struct rk_mpp_activation *activation =
		READ_ONCE(job->current_activation);
	struct rk_mpp_session *session = job->session;
	enum rk_mpp_activation_transition_reason reason;
	bool finalized = false;

	if (!activation || activation->job != job || !final_result)
		return false;
	mutex_lock(&session->lock);
	if (activation->outcome_finalized)
		goto unlock;
	reason = rk_mpp_transition_reason_valid(activation->transition_reason) ?
		 activation->transition_reason : RK_MPP_TRANSITION_START_FAILURE;
	if (!rk_mpp_job_note_terminal_reason_locked(job, reason, result) ||
	    !rk_mpp_activation_arbitrate(activation, &result))
		goto unlock;
	activation->outcome_finalized = true;
	*final_result = result;
	finalized = true;
unlock:
	mutex_unlock(&session->lock);

	return finalized;
}

static bool
rk_mpp_activation_drain_resources(struct rk_mpp_activation *activation)
{
	struct rk_mpp_job *job = activation ? activation->job : NULL;

	if (!job || activation != READ_ONCE(job->current_activation))
		return false;
	if (activation->resource_state !=
			RK_MPP_ACTIVATION_RESOURCES_PRISTINE &&
	    activation->resource_state != RK_MPP_ACTIVATION_RESOURCES_OWNED)
		return false;

	rk_mpp_rkvenc2_dchs_release(job);
	rk_mpp_rkvdec2_release_link_table(job);
	if (WARN_ON_ONCE(rk_mpp_rkvdec2_job_has_live_leases(job)) ||
	    WARN_ON_ONCE(rk_mpp_job_resources(job)->rkvenc_dchs_active))
		return false;
	memset(&activation->resources, 0, sizeof(activation->resources));
	activation->resource_state = RK_MPP_ACTIVATION_RESOURCES_DRAINED;

	return true;
}

/*
 * Sole successful terminal tail.  It fixes the result first, drains every
 * activation-owned backend lease, releases the exact selected-core and
 * dispatch identities, and only then publishes DONE.  Quarantine never calls
 * this function, so it cannot accidentally report a leak-free completion.
 */
static bool rk_mpp_job_complete(struct rk_mpp_job *job, int result)
{
	struct rk_mpp_session *session = job->session;
	struct rk_mpp_activation *activation =
		READ_ONCE(job->current_activation);
	u64 hw_elapsed_ns;
	int final_result;

	rk_mpp_job_note_hw_done(job);
	hw_elapsed_ns = rk_mpp_job_resources(job)->hw_elapsed_ns;
	rk_mpp_job_record_hw_stats(job);
	if (WARN_ON_ONCE(!rk_mpp_activation_finalize_result(job, result,
							    &final_result)))
		return false;
	if (WARN_ON_ONCE(!rk_mpp_activation_drain_resources(activation)))
		return false;
	/*
	 * Record DONE while the activation still holds its core: releasing it
	 * clears selected_hw and drops the core reference, after which the
	 * event could name no core.
	 */
	rk_mpp_debug_record_job(job, RK_MPP_DEBUG_DONE, final_result, 0,
				hw_elapsed_ns);
	if (WARN_ON_ONCE(!rk_mpp_activation_release_selected_hw(activation)))
		return false;
	rk_mpp_scheduler_release_session(job);
	rk_mpp_job_publish_outcome(job, final_result);
	atomic_inc(&session->srv->completed_job_count);
	if (final_result)
		atomic_inc(&session->srv->failed_job_count);
	rk_mpp_session_poll_notify(session);
	schedule_work(&session->srv->sched_work);

	return true;
}

static void rk_mpp_job_unqueue_locked(struct rk_mpp_job *job)
{
	list_del_init(&job->sched_link);
	atomic_dec(&job->current_activation->selected_hw->queued_job_count);
	atomic_dec(&job->session->srv->queued_job_count);
}

static bool rk_mpp_job_dequeue(struct rk_mpp_job *job)
{
	struct rk_mpp_service *srv = job->session->srv;
	bool removed = false;

	mutex_lock(&srv->sched_lock);
	if (!list_empty(&job->sched_link)) {
		rk_mpp_job_unqueue_locked(job);
		removed = true;
	}
	mutex_unlock(&srv->sched_lock);

	if (removed)
		rk_mpp_job_put(job);

	return removed;
}

static void rk_mpp_hw_abort_queued_matching(struct rk_mpp_hw *target,
					    bool ccu_dependents, int result,
					    enum rk_mpp_activation_transition_reason reason)
{
	struct rk_mpp_service *srv = target->srv;
	struct rk_mpp_job *job, *tmp;
	LIST_HEAD(aborted);

	mutex_lock(&srv->sched_lock);
	list_for_each_entry_safe(job, tmp, &srv->queued_jobs, sched_link) {
		if (ccu_dependents ?
		    job->current_activation->selected_hw->ccu_node != target->dev->of_node :
		    job->current_activation->selected_hw != target)
			continue;

		WRITE_ONCE(job->canceled, true);
		rk_mpp_job_unqueue_locked(job);
		list_add_tail(&job->abort_link, &aborted);
	}
	mutex_unlock(&srv->sched_lock);

	/*
	 * rk_mpp_job_unqueue_locked() left sched_link empty, so a racing
	 * rk_mpp_job_dequeue() correctly reports the job as no longer queued:
	 * it decrements no counter and drops no reference, leaving the queue
	 * reference owned by this sweep alone.
	 */
	list_for_each_entry_safe(job, tmp, &aborted, abort_link) {
		list_del_init(&job->abort_link);
		mutex_lock(&job->session->lock);
		WARN_ON_ONCE(!rk_mpp_job_note_terminal_reason_locked(job, reason,
								     result));
		mutex_unlock(&job->session->lock);
		rk_mpp_job_complete(job, result);
		rk_mpp_job_put(job);
	}
}

static void
rk_mpp_hw_abort_queued(struct rk_mpp_hw *hw, int result,
		       enum rk_mpp_activation_transition_reason reason)
{
	rk_mpp_hw_abort_queued_matching(hw, false, result, reason);
}

static void
rk_mpp_hw_abort_ccu_queued(struct rk_mpp_hw *ccu, int result,
			   enum rk_mpp_activation_transition_reason reason)
{
	rk_mpp_hw_abort_queued_matching(ccu, true, result, reason);
}

static void rk_mpp_hw_quarantine_irq(struct rk_mpp_hw *hw)
{
	if (!hw->irq_registered)
		return;

	atomic_inc(&hw->irq_disable_depth);
	disable_irq_nosync(hw->irq);
}

static void rk_mpp_hw_handle_reset_failure(struct rk_mpp_hw *hw, int error)
{
	struct rk_mpp_service *srv = hw->srv;
	struct rk_mpp_hw *dependent;
	bool ccu_failure;
	bool newly_failed = false;

	ccu_failure = !hw->match->contributes_support;
	mutex_lock(&srv->hw_lock);
	/*
	 * Removal drops the object from hw_list before it attempts the final
	 * stop. A failed stop still has to quarantine that exact object (and,
	 * for a coordinator, every remaining dependent), so list membership
	 * cannot gate the failed state.
	 */
	if (!READ_ONCE(hw->recovery_failed)) {
		WRITE_ONCE(hw->recovery_failed, true);
		rk_mpp_hw_quarantine_irq(hw);
		newly_failed = true;

		if (ccu_failure) {
			list_for_each_entry(dependent, &srv->hw_list, link) {
				if (dependent->ccu_node != hw->dev->of_node ||
				    READ_ONCE(dependent->recovery_failed))
					continue;

				WRITE_ONCE(dependent->recovery_failed, true);
				rk_mpp_hw_quarantine_irq(dependent);
			}
		}
		rk_mpp_refresh_hw_support_locked(srv);
	}
	mutex_unlock(&srv->hw_lock);

	if (!newly_failed)
		return;

	atomic_inc(&srv->recovery_failure_count);
	dev_err(hw->dev, "%s core %d quarantined after recovery failure: %d\n",
		hw->match->name, hw->core_id, error);
	if (ccu_failure)
		rk_mpp_hw_abort_ccu_queued(hw, -EIO,
					   RK_MPP_TRANSITION_CCU_DEPENDENT_ABORT);
	else
		rk_mpp_hw_abort_queued(hw, -EIO,
				       RK_MPP_TRANSITION_START_FAILURE);
}

static struct rk_mpp_dma_group *
rk_mpp_dma_group_find_locked(struct iommu_group *group)
{
	struct rk_mpp_dma_group *dma_group;

	list_for_each_entry(dma_group, &rk_mpp_srv.dma_groups, link) {
		if (dma_group->group == group)
			return dma_group;
	}

	return NULL;
}

static int rk_mpp_dma_group_validate_device(struct device *dev, void *data)
{
	const struct of_device_id *match;

	match = of_match_device(rk_mpp_hw_of_match, dev);
	if (!match)
		return -EXDEV;
	if (!dev->iommu || dev->iommu->require_direct)
		return -EPERM;

	return 0;
}

static int rk_mpp_dma_group_register(struct rk_mpp_hw *hw)
{
	struct iommu_domain *attached_domain;
	struct rk_mpp_dma_group *dma_group;
	struct iommu_group *group;
	int ret;

	INIT_LIST_HEAD(&hw->dma_group_link);
	group = iommu_group_get(hw->dev);
	if (!group)
		return 0;

	attached_domain = iommu_get_domain_for_dev(hw->dev);
	if (!attached_domain ||
	    (!iommu_is_dma_domain(attached_domain) &&
	     attached_domain->type != IOMMU_DOMAIN_IDENTITY)) {
		ret = -EIO;
		goto err_put_group;
	}

	mutex_lock(&rk_mpp_srv.dma_group_lock);
	dma_group = rk_mpp_dma_group_find_locked(group);
	if (dma_group) {
		if (dma_group->isolated ||
		    attached_domain != dma_group->dma_domain ||
		    iommu_get_domain_for_dev(hw->dev) !=
			    dma_group->dma_domain) {
			ret = -EIO;
			goto err_unlock;
		}

		hw->dma_group = dma_group;
		list_add_tail(&hw->dma_group_link, &dma_group->members);
		dma_group->member_count++;
		mutex_unlock(&rk_mpp_srv.dma_group_lock);
		iommu_group_put(group);
		return 0;
	}

	ret = iommu_group_for_each_dev(group, NULL,
				       rk_mpp_dma_group_validate_device);
	if (ret)
		goto err_unlock;

	dma_group = kzalloc(sizeof(*dma_group), GFP_KERNEL);
	if (!dma_group) {
		ret = -ENOMEM;
		goto err_unlock;
	}
	dma_group->isolate_domain = iommu_paging_domain_alloc(hw->dev);
	if (IS_ERR(dma_group->isolate_domain)) {
		ret = PTR_ERR(dma_group->isolate_domain);
		kfree(dma_group);
		goto err_unlock;
	}

	INIT_LIST_HEAD(&dma_group->members);
	dma_group->group = group;
	dma_group->dma_domain = attached_domain;
	dma_group->member_count = 1;
	hw->dma_group = dma_group;
	list_add_tail(&hw->dma_group_link, &dma_group->members);
	list_add_tail(&dma_group->link, &rk_mpp_srv.dma_groups);
	mutex_unlock(&rk_mpp_srv.dma_group_lock);

	return 0;

err_unlock:
	mutex_unlock(&rk_mpp_srv.dma_group_lock);
err_put_group:
	iommu_group_put(group);
	return dev_err_probe(hw->dev, ret,
			     "DMA group cannot provide terminal isolation\n");
}

static void rk_mpp_dma_group_unregister(struct rk_mpp_hw *hw)
{
	struct rk_mpp_dma_group *dma_group = hw->dma_group;
	bool release = false;

	if (!dma_group)
		return;

	mutex_lock(&rk_mpp_srv.dma_group_lock);
	if (!list_empty(&hw->dma_group_link)) {
		list_del_init(&hw->dma_group_link);
		dma_group->member_count--;
	}
	hw->dma_group = NULL;
	if (!dma_group->member_count && !dma_group->isolated) {
		list_del_init(&dma_group->link);
		release = true;
	}
	mutex_unlock(&rk_mpp_srv.dma_group_lock);

	if (!release)
		return;

	iommu_domain_free(dma_group->isolate_domain);
	iommu_group_put(dma_group->group);
	kfree(dma_group);
}

/*
 * Permanently switch the complete IOMMU group to a preallocated empty domain.
 * Reset failure is a fatal hardware event, so this driver intentionally never
 * restores a poisoned group: doing so could reopen DMA from a coordinator or
 * sibling core whose stop was never proved. A later probe detects the
 * non-default domain and fails; reboot is the recovery boundary.
 */
static int rk_mpp_dma_group_isolate(struct rk_mpp_hw *hw, int error)
{
	struct rk_mpp_dma_group *dma_group = hw->dma_group;
	struct rk_mpp_hw *member;
	int ret;

	if (!dma_group)
		return -ENODEV;

	mutex_lock(&rk_mpp_srv.dma_group_lock);
	if (dma_group->isolated) {
		mutex_unlock(&rk_mpp_srv.dma_group_lock);
		return 0;
	}

	ret = iommu_group_for_each_dev(dma_group->group, NULL,
				       rk_mpp_dma_group_validate_device);
	if (ret)
		goto err_unlock;
	if (iommu_get_domain_for_dev(hw->dev) != dma_group->dma_domain) {
		ret = -EBUSY;
		goto err_unlock;
	}

	/*
	 * Bar admission on every bound client before changing the group-wide
	 * translation. Existing jobs retain their resources until the empty
	 * domain is attached; their timeout/removal paths can then finish them.
	 */
	list_for_each_entry(member, &dma_group->members, dma_group_link)
		rk_mpp_hw_handle_reset_failure(member, error);

	ret = iommu_attach_group(dma_group->isolate_domain,
				 dma_group->group);
	if (ret)
		goto err_unlock;
	if (iommu_get_domain_for_dev(hw->dev) !=
	    dma_group->isolate_domain) {
		ret = -EIO;
		goto err_unlock;
	}

	dma_group->isolated = true;
	list_for_each_entry(member, &dma_group->members, dma_group_link)
		WRITE_ONCE(member->terminally_stopped, true);
	mutex_unlock(&rk_mpp_srv.dma_group_lock);

	dev_crit(hw->dev,
		 "DMA group permanently isolated after terminal recovery failure\n");
	return 0;

err_unlock:
	mutex_unlock(&rk_mpp_srv.dma_group_lock);
	return ret;
}

static void rk_mpp_dma_groups_destroy(void)
{
	struct rk_mpp_dma_group *dma_group;
	struct rk_mpp_dma_group *tmp;
	LIST_HEAD(orphaned);

	mutex_lock(&rk_mpp_srv.dma_group_lock);
	list_splice_init(&rk_mpp_srv.dma_groups, &orphaned);
	mutex_unlock(&rk_mpp_srv.dma_group_lock);

	list_for_each_entry_safe(dma_group, tmp, &orphaned, link) {
		list_del_init(&dma_group->link);
		WARN_ON_ONCE(dma_group->member_count);
		if (dma_group->isolated) {
			/*
			 * The group still references this domain. Leaking the
			 * domain and group reference is deliberate: freeing or
			 * detaching either would reopen DMA after an unproved
			 * hardware stop.
			 */
			pr_crit("leaving terminally isolated DMA group wedged until reboot\n");
		} else {
			iommu_domain_free(dma_group->isolate_domain);
			iommu_group_put(dma_group->group);
		}
		kfree(dma_group);
	}
}

static struct rk_mpp_job *
rk_mpp_scheduler_take_job(struct rk_mpp_service *srv)
{
	struct rk_mpp_job *job;
	u64 scan_stamp;

	mutex_lock(&srv->sched_lock);
	scan_stamp = ++srv->sched_scan_stamp;
	list_for_each_entry(job, &srv->queued_jobs, sched_link) {
		struct rk_mpp_session *session = job->session;

		/*
		 * Never start a job while an earlier job of the same session
		 * is still queued. The original scheduler ran consecutive frames
		 * on both decoder cores in parallel, but the hardware inter-core
		 * reference handshake only paired a consumer with a producer that
		 * had already started. Starting frame N+1 with frame N still queued
		 * therefore let reference fetches free-run against unfinished
		 * memory. The queue is FIFO per session, so this scan stamp holds
		 * back everything behind a job that could not start. The active
		 * dispatch token below additionally blocks even in-order overlap.
		 */
		if (session->sched_defer_stamp == scan_stamp)
			continue;
		if (rk_mpp_job_serializes_session(job) &&
		    rk_mpp_dispatch_lease_active_locked(session))
			continue;

		if (!READ_ONCE(job->canceled) &&
		    rk_mpp_hw_usable(job->current_activation->selected_hw) &&
		    rk_mpp_hw_is_idle(job->current_activation->selected_hw)) {
			if (rk_mpp_job_serializes_session(job))
				rk_mpp_dispatch_lease_acquire_locked(job);
			rk_mpp_job_unqueue_locked(job);
			mutex_unlock(&srv->sched_lock);
			return job;
		}

		session->sched_defer_stamp = scan_stamp;
	}
	mutex_unlock(&srv->sched_lock);

	return NULL;
}

static void rk_mpp_scheduler_work(struct work_struct *work)
{
	struct rk_mpp_service *srv =
		container_of(work, struct rk_mpp_service, sched_work);
	struct rk_mpp_job *job;

	while ((job = rk_mpp_scheduler_take_job(srv))) {
		struct rk_mpp_hw *hw = rk_mpp_job_get_hw(job);
		const struct rk_mpp_backend_ops *ops = hw ? hw->match->ops : NULL;
		const struct rk_mpp_reg_image *image =
			rk_mpp_job_sealed_image(job);
		int ret;

		rk_mpp_count_dispatched_core(job);
		rk_mpp_debug_record_job(job, RK_MPP_DEBUG_DISPATCH, 0, 0, 0);
		if (READ_ONCE(job->canceled))
			ret = -ECANCELED;
		else if (!hw)
			ret = -ENODEV;
		else if (!ops || !ops->submit)
			ret = -EOPNOTSUPP;
		else if (IS_ERR(image))
			ret = PTR_ERR(image);
		else {
			/*
			 * An IOMMU fault that arrived after the core's last job
			 * would refuse this one.  Let the worker clear it first.
			 */
			flush_work(&hw->iommu_fault_work);
			ret = ops->submit(job, image);
		}

		/*
		 * Having unqueued the job, this worker is its only completer
		 * until a submit succeeds and hands it to the active slot.  A
		 * racing session abort only marks the job canceled, which
		 * fails the submit, and leaves the completion to this call.
		 */
		if (ret) {
			if (ret == -EOPNOTSUPP)
				atomic_inc(&srv->unsupported_count);
			rk_mpp_debug_record_job(job, RK_MPP_DEBUG_SUBMIT_FAIL,
						ret, 0, 0);
			rk_mpp_job_complete(job, ret);
		}

		rk_mpp_hw_put(hw);
		rk_mpp_job_put(job);
	}
}

static bool rk_mpp_hw_reg_range_valid(struct rk_mpp_hw *hw, u32 region,
				      u32 offset, u32 size)
{
	if (region >= RK_MPP_MAX_HW_REGS || !hw->regs[region])
		return false;
	if (offset > hw->reg_size[region] ||
	    size > hw->reg_size[region] - offset)
		return false;

	return true;
}

static bool
rk_mpp_rkvdec2_link_regs_ready(struct rk_mpp_hw *hw,
			       const struct rk_mpp_rkvdec2_link_info *info)
{
	return rk_mpp_hw_reg_range_valid(hw, RK_MPP_RKVDEC_LINK_REGION,
					 info->irq_base, sizeof(u32));
}

static bool rk_mpp_rkvdec2_ccu_regs_ready(struct rk_mpp_hw *ccu)
{
	return ccu &&
	       rk_mpp_hw_reg_range_valid(ccu, 0, RK_MPP_RKVDEC_CCU_CTRL_BASE,
					 sizeof(u32)) &&
	       rk_mpp_hw_reg_range_valid(ccu, 0, RK_MPP_RKVDEC_CCU_CFG_ADDR_BASE,
					 sizeof(u32)) &&
	       rk_mpp_hw_reg_range_valid(ccu, 0, RK_MPP_RKVDEC_CCU_LINK_MODE_BASE,
					 sizeof(u32)) &&
	       rk_mpp_hw_reg_range_valid(ccu, 0, RK_MPP_RKVDEC_CCU_CFG_DONE_BASE,
					 sizeof(u32)) &&
	       rk_mpp_hw_reg_range_valid(ccu, 0, RK_MPP_RKVDEC_CCU_WORK_BASE,
					 sizeof(u32)) &&
	       rk_mpp_hw_reg_range_valid(ccu, 0, RK_MPP_RKVDEC_CCU_CORE_WORK_BASE,
					 sizeof(u32)) &&
	       rk_mpp_hw_reg_range_valid(ccu, 0, RK_MPP_RKVDEC_CCU_CORE_STA_BASE,
					 sizeof(u32)) &&
	       rk_mpp_hw_reg_range_valid(ccu, 0, RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE,
					 sizeof(u32));
}

static bool rk_mpp_rkvdec2_soft_ccu_regs_ready(struct rk_mpp_hw *ccu)
{
	return ccu &&
	       rk_mpp_hw_reg_range_valid(ccu, 0, RK_MPP_RKVDEC_CCU_WORK_BASE,
					 sizeof(u32)) &&
	       rk_mpp_hw_reg_range_valid(ccu, 0, RK_MPP_RKVDEC_CCU_WORK_MODE_BASE,
					 sizeof(u32)) &&
	       rk_mpp_hw_reg_range_valid(ccu, 0, RK_MPP_RKVDEC_CCU_CORE_WORK_BASE,
					 sizeof(u32)) &&
	       rk_mpp_hw_reg_range_valid(ccu, 0, RK_MPP_RKVDEC_CCU_CORE_STA_BASE,
					 sizeof(u32));
}

static int rk_mpp_cluster_arm_soft_ccu(struct rk_mpp_job *job)
{
	const struct rk_mpp_rkvdec2_link_info *link_info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	struct rk_mpp_hw *ccu = rk_mpp_job_resources(job)->rkvdec_ccu;
	struct rk_mpp_cluster *cluster;
	void __iomem *ccu_regs;
	void __iomem *link;

	if (!hw || !ccu || !rk_mpp_rkvdec2_link_regs_ready(hw, link_info) ||
	    !rk_mpp_rkvdec2_soft_ccu_regs_ready(ccu))
		return -EOPNOTSUPP;
	cluster = READ_ONCE(ccu->cluster);
	if (rk_mpp_cluster_validate_job(cluster, job))
		return -EXDEV;
	if (!hw->core_mask)
		return -EINVAL;

	lockdep_assert_held(&ccu->run_lock);
	/* Arming writes the core's link regs and the coordinator regs. */
	rk_mpp_hw_assert_powered(hw);
	rk_mpp_hw_assert_powered(ccu);
	link = hw->regs[RK_MPP_RKVDEC_LINK_REGION];
	writel_relaxed(RK_MPP_RKVDEC_LINK_CORE_WORK_MODE |
		       RK_MPP_RKVDEC_LINK_CCU_WORK_MODE,
		       link + link_info->irq_base);

	ccu_regs = ccu->regs[0];
	writel_relaxed(RK_MPP_RKVDEC_CCU_WORK_EN,
		       ccu_regs + RK_MPP_RKVDEC_CCU_WORK_BASE);
	writel_relaxed(RK_MPP_RKVDEC_CCU_WORK_MODE,
		       ccu_regs + RK_MPP_RKVDEC_CCU_WORK_MODE_BASE);
	writel_relaxed(hw->core_mask,
		       ccu_regs + RK_MPP_RKVDEC_CCU_CORE_WORK_BASE);

	return 0;
}

/*
 * BSP contract (rkvdec2_soft_ccu_enqueue): CORE_STA is the last CCU word
 * before the start doorbell, written back-to-back with it, and the whole
 * arm -> core cache/task-register setup -> CORE_STA -> START sequence is
 * one critical section. The BSP gets both from its single taskqueue
 * worker; the submit path's continuous ccu->run_lock hold is this
 * driver's substitute. The coordinator gates core clocks in CCU work
 * mode: leaving a core registered across a sibling transition lets the
 * CCU re-gate it, and any later write to the gated register file stalls
 * the interconnect (silent dual-core mpi_dec_mt START wedge, 2026-07-29;
 * mpi_dec_h265 first-submit wedge through the then-unlocked cache and
 * task-register window, 2026-07-30). The caller holds ccu->run_lock from
 * before rk_mpp_cluster_arm_soft_ccu() until this helper returns.
 */
static int
rk_mpp_cluster_publish_soft_ccu_job(struct rk_mpp_job *job, u64 generation,
				    u32 start_value)
{
	const struct rk_mpp_reg_image *image = rk_mpp_job_sealed_image(job);
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	struct rk_mpp_hw *ccu = rk_mpp_job_resources(job)->rkvdec_ccu;
	struct rk_mpp_cluster *cluster = READ_ONCE(ccu->cluster);

	lockdep_assert_held(&hw->run_lock);
	lockdep_assert_held(&ccu->run_lock);
	if (IS_ERR(image))
		return PTR_ERR(image);
	if (rk_mpp_cluster_validate_job(cluster, job))
		return -EXDEV;
	if (!rk_mpp_rkvdec2_soft_ccu_regs_ready(ccu))
		return -EOPNOTSUPP;

	if (!rk_mpp_hw_usable(ccu) || !rk_mpp_hw_usable(hw) ||
	    READ_ONCE(job->canceled))
		return READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
	/* CORE_STA hits the coordinator; START hits the core. */
	rk_mpp_hw_assert_powered(ccu);
	rk_mpp_hw_assert_powered(hw);
	writel_relaxed(hw->core_mask,
		       ccu->regs[0] + RK_MPP_RKVDEC_CCU_CORE_STA_BASE);
	rk_mpp_hw_schedule_timeout(hw);
	if (rk_mpp_hw_publish_register_lease(hw, generation)) {
		rk_mpp_hw_cancel_timeout(hw);
		return -ENODEV;
	}
	/* Publish the register image and watchdog generation before START. */
	wmb();
	writel(start_value | RK_MPP_RKVDEC_START_EN,
	       hw->regs[0] + RK_MPP_RKVDEC_START_BASE);

	return 0;
}

static int rk_mpp_rkvdec2_publish_and_start_core(struct rk_mpp_job *job,
						 u64 generation,
						 u32 start_value)
{
	const struct rk_mpp_reg_image *image = rk_mpp_job_sealed_image(job);
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;

	lockdep_assert_held(&hw->run_lock);
	if (IS_ERR(image))
		return PTR_ERR(image);
	if (rk_mpp_job_resources(job)->rkvdec_ccu)
		return rk_mpp_cluster_publish_soft_ccu_job(job, generation,
							   start_value);

	rk_mpp_hw_assert_powered(hw);
	rk_mpp_hw_schedule_timeout(hw);
	if (rk_mpp_hw_publish_register_lease(hw, generation)) {
		rk_mpp_hw_cancel_timeout(hw);
		return -ENODEV;
	}
	/* Publish the register image and watchdog generation before START. */
	wmb();
	writel(start_value | RK_MPP_RKVDEC_START_EN,
	       hw->regs[0] + RK_MPP_RKVDEC_START_BASE);

	return 0;
}

static int rk_mpp_rkvdec2_acquire_soft_ccu(struct rk_mpp_job *job)
{
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	struct rk_mpp_hw *ccu;
	int ret;

	if (!rk_mpp_rkvdec2_soft_ccu_enabled(hw))
		return 0;

	if (!rk_mpp_job_resources(job)->rkvdec_ccu) {
		rk_mpp_job_resources(job)->rkvdec_ccu =
			rk_mpp_hw_get_ccu_for_core(job->session->srv, hw);
		if (!rk_mpp_job_resources(job)->rkvdec_ccu)
			return -ENODEV;
	}
	ccu = rk_mpp_job_resources(job)->rkvdec_ccu;
	if (!rk_mpp_rkvdec2_soft_ccu_regs_ready(ccu))
		return -EOPNOTSUPP;

	ret = rk_mpp_rkvdec2_acquire_ccu_power(job, ccu, NULL);
	if (ret)
		return ret;
	if (!rk_mpp_hw_usable(ccu))
		return -ENODEV;

	/*
	 * BSP contract (rkvdec2_ccu_power_on/off): while the coordinator is
	 * in work mode, every core it may schedule stays powered; cores and
	 * coordinator power off together only when the queue idles. Without
	 * the group hold, a sibling left registered in CORE_WORK by the
	 * previous session autosuspends ~200 ms after that session closes —
	 * inside the next session's first-frame window — and the coordinator
	 * poke at the gated register file stalls the interconnect
	 * (mpi_dec_mt_h264 -> mpi_dec_h265 first-submit wedge, 2026-07-30;
	 * mpi_dec_h265 alone passes on a fresh boot). The refcounted cluster
	 * lease is attached to one listed job at a time
	 * and released with the final job's coordinator reference in the common
	 * CCU-release path.
	 */
	if (!rk_mpp_cluster_power_lease_core_count(job)) {
		u32 ccu_cores = 0;

		ret = rk_mpp_rkvdec2_ccu_core_mask(job->session->srv, ccu,
						   hw, &ccu_cores);
		if (ret)
			return ret;
		ret = rk_mpp_cluster_power_lease_acquire(job, ccu_cores);
		if (ret)
			return ret;
	}

	return 0;
}

static int rk_mpp_rkvdec2_ccu_core_mask(struct rk_mpp_service *srv,
					struct rk_mpp_hw *ccu,
					struct rk_mpp_hw *core,
					u32 *mask)
{
	struct rk_mpp_hw *hw;
	u32 core_mask = 0;
	int ret = 0;

	if (!srv || !ccu || !ccu->dev || !core || !mask)
		return -EINVAL;

	mutex_lock(&srv->hw_lock);
	if (!rk_mpp_rkvdec2_hard_ccu_dma_ready_locked(srv, core)) {
		ret = -EXDEV;
		goto unlock;
	}
	list_for_each_entry(hw, &srv->hw_list, link) {
		if (rk_mpp_hw_usable(hw) &&
		    hw->ccu_node == ccu->dev->of_node)
			core_mask |= hw->core_mask;
	}

unlock:
	mutex_unlock(&srv->hw_lock);
	if (ret)
		return ret;

	*mask = core_mask;
	return 0;
}

static int rk_mpp_hw_read_clk_rates(struct rk_mpp_hw *hw)
{
	struct device *dev = hw->dev;
	int count;
	int ret;

	if (!hw->num_clks)
		return 0;

	count = device_property_count_u32(dev, "rockchip,normal-rates");
	if (count == -EINVAL || count == -ENODATA)
		return 0;
	if (count < 0)
		return count;
	if (!count)
		return 0;

	if (count != hw->num_clks) {
		dev_warn(dev, "ignoring %d normal clock rates for %d clocks\n",
			 count, hw->num_clks);
		return 0;
	}

	hw->normal_rates = devm_kcalloc(dev, count, sizeof(*hw->normal_rates),
					GFP_KERNEL);
	if (!hw->normal_rates)
		return -ENOMEM;

	ret = device_property_read_u32_array(dev, "rockchip,normal-rates",
					     hw->normal_rates, count);
	if (ret)
		return ret;

	return 0;
}

static void rk_mpp_hw_apply_clk_rates(struct rk_mpp_hw *hw)
{
	int i;

	for (i = 0; hw->normal_rates && i < hw->num_clks; i++) {
		u32 rate = hw->normal_rates[i];
		int ret;

		if (!rate)
			continue;

		ret = clk_set_rate(hw->clks[i].clk, rate);
		if (ret)
			dev_warn_ratelimited(hw->dev,
					     "failed to set %s to %u Hz: %d\n",
					     hw->clks[i].id ?: "clock", rate, ret);
	}
}

static struct clk *rk_mpp_hw_find_clk(struct rk_mpp_hw *hw, const char *id)
{
	int i;

	for (i = 0; i < hw->num_clks; i++) {
		if (hw->clks[i].id && !strcmp(hw->clks[i].id, id))
			return hw->clks[i].clk;
	}

	return NULL;
}

static void
rk_mpp_reset_domain_init(struct rk_mpp_reset_domain *domain,
			 struct device_node *node)
{
	domain->node = node;
	domain->backend_ops = &rk_mpp_reset_control_backend_ops;
	mutex_init(&domain->lock);
	INIT_LIST_HEAD(&domain->members);
	domain->reset_domain_state = RK_MPP_RESET_DOMAIN_IDLE;
}

/* The caller transfers one OF-node reference only when a slot is added. */
static struct rk_mpp_reset_domain *
rk_mpp_reset_domain_get_locked(struct rk_mpp_service *srv,
			       struct device_node *node, bool *added)
{
	struct rk_mpp_reset_domain *domain;
	u32 i;

	lockdep_assert_held(&srv->hw_lock);
	*added = false;
	for (i = 0; i < srv->reset_domain_count; i++) {
		domain = &srv->reset_domains[i];
		if (domain->node == node)
			return domain;
	}
	if (srv->reset_domain_count >= ARRAY_SIZE(srv->reset_domains))
		return ERR_PTR(-ENOSPC);

	domain = &srv->reset_domains[srv->reset_domain_count++];
	rk_mpp_reset_domain_init(domain, node);
	*added = true;

	return domain;
}

static int
rk_mpp_reset_domain_register_member(struct rk_mpp_reset_domain *domain,
				    struct rk_mpp_hw *hw)
{
	int ret = 0;

	mutex_lock(&domain->lock);
	if (READ_ONCE(hw->reset_domain) ||
	    !list_empty(&hw->reset_domain_link)) {
		ret = -EEXIST;
		goto out_unlock;
	}

	list_add_tail(&hw->reset_domain_link, &domain->members);
	domain->reset_domain_member_count++;
	WRITE_ONCE(hw->reset_domain, domain);
out_unlock:
	mutex_unlock(&domain->lock);

	return ret;
}

static int rk_mpp_reset_domain_unregister_member(struct rk_mpp_hw *hw)
{
	struct rk_mpp_reset_domain *domain = READ_ONCE(hw->reset_domain);
	int ret = 0;

	if (!domain)
		return 0;

	mutex_lock(&domain->lock);
	if (WARN_ON_ONCE(domain->reset_domain_responsible == hw)) {
		domain->reset_domain_responsible = NULL;
		WRITE_ONCE(domain->reset_domain_state,
			   RK_MPP_RESET_DOMAIN_FAILED);
	}
	if (WARN_ON_ONCE(list_empty(&hw->reset_domain_link) ||
			 !domain->reset_domain_member_count)) {
		ret = -ENOENT;
		goto out_unlock;
	}

	list_del_init(&hw->reset_domain_link);
	domain->reset_domain_member_count--;
	WRITE_ONCE(hw->reset_domain, NULL);
out_unlock:
	mutex_unlock(&domain->lock);

	return ret;
}

static void rk_mpp_reset_domain_unregister_action(void *data)
{
	struct rk_mpp_hw *hw = data;

	WARN_ON_ONCE(rk_mpp_reset_domain_unregister_member(hw));
}

/*
 * Begin one complete reset-domain transaction and return with the innermost
 * leaf mutex held. FAILED is an observed outcome, not a permanent admission
 * bar: a later operation may retry.
 */
static int
rk_mpp_reset_domain_begin(struct rk_mpp_hw *hw,
			  enum rk_mpp_reset_domain_state operation,
			  const struct rk_mpp_cluster_reset_request *request)
{
	struct rk_mpp_reset_domain *domain = READ_ONCE(hw->reset_domain);
	int ret = 0;

	if (WARN_ON_ONCE(!domain))
		return -ENODEV;
	if (WARN_ON_ONCE(operation != RK_MPP_RESET_DOMAIN_POWER_DEASSERT &&
			 operation != RK_MPP_RESET_DOMAIN_RESETTING))
		return -EINVAL;

	mutex_lock(&domain->lock);
	if (READ_ONCE(hw->reset_domain) != domain ||
	    list_empty(&hw->reset_domain_link)) {
		ret = -ENODEV;
		goto out_unlock;
	}

	if (WARN_ON_ONCE(domain->reset_domain_responsible ||
			 (domain->reset_domain_state != RK_MPP_RESET_DOMAIN_IDLE &&
			  domain->reset_domain_state != RK_MPP_RESET_DOMAIN_FAILED))) {
		ret = -EBUSY;
		goto out_unlock;
	}
	if (request) {
		ret = rk_mpp_cluster_reset_valid_locked(domain, request);
		if (ret)
			goto out_unlock;
	}

	domain->reset_domain_responsible = hw;
	WRITE_ONCE(domain->reset_domain_state, operation);
	if (operation == RK_MPP_RESET_DOMAIN_RESETTING) {
		domain->reset_domain_epoch++;
		if (!domain->reset_domain_epoch)
			domain->reset_domain_epoch++;
	}

	return 0;

out_unlock:
	mutex_unlock(&domain->lock);
	return ret;
}

static void rk_mpp_reset_domain_finish(struct rk_mpp_hw *hw, int error)
{
	struct rk_mpp_reset_domain *domain = READ_ONCE(hw->reset_domain);

	lockdep_assert_held(&domain->lock);
	WARN_ON_ONCE(domain->reset_domain_responsible != hw);

	WRITE_ONCE(domain->reset_domain_state,
		   error ? RK_MPP_RESET_DOMAIN_FAILED :
		   RK_MPP_RESET_DOMAIN_IDLE);
	domain->reset_domain_responsible = NULL;
	mutex_unlock(&domain->lock);
}

/* No raw MPP reset-control write belongs outside these two backend leaves. */
static int
rk_mpp_reset_control_backend_assert(struct rk_mpp_reset_domain *domain,
				    struct rk_mpp_hw *hw)
{
	lockdep_assert_held(&domain->lock);
	return reset_control_assert(hw->resets);
}

static int
rk_mpp_reset_control_backend_deassert(struct rk_mpp_reset_domain *domain,
				      struct rk_mpp_hw *hw)
{
	lockdep_assert_held(&domain->lock);
	return reset_control_deassert(hw->resets);
}

static const struct rk_mpp_reset_backend_ops
rk_mpp_reset_control_backend_ops = {
	.assert = rk_mpp_reset_control_backend_assert,
	.deassert = rk_mpp_reset_control_backend_deassert,
};

static int rk_mpp_reset_domain_assert(struct rk_mpp_hw *hw)
{
	struct rk_mpp_reset_domain *domain = READ_ONCE(hw->reset_domain);

	lockdep_assert_held(&domain->lock);
	return domain->backend_ops->assert(domain, hw);
}

static int rk_mpp_reset_domain_deassert(struct rk_mpp_hw *hw)
{
	struct rk_mpp_reset_domain *domain = READ_ONCE(hw->reset_domain);

	lockdep_assert_held(&domain->lock);
	return domain->backend_ops->deassert(domain, hw);
}

/*
 * Complete single-target operations. Failure handling remains outside the
 * domain mutex because rk_mpp_hw_handle_reset_failure() takes srv->hw_lock.
 */
static int rk_mpp_reset_domain_power_deassert(struct rk_mpp_hw *hw)
{
	int ret;

	ret = rk_mpp_reset_domain_begin(hw,
					RK_MPP_RESET_DOMAIN_POWER_DEASSERT,
					NULL);
	if (ret)
		return ret;

	if (atomic_read(&hw->reset_pulse_active))
		atomic_inc(&hw->srv->reset_deassert_contended_count);
	ret = rk_mpp_reset_domain_deassert(hw);
	rk_mpp_reset_domain_finish(hw, ret);

	return ret;
}

static int
rk_mpp_reset_domain_recovery_pulse(struct rk_mpp_hw *hw, u64 *epoch)
{
	struct rk_mpp_reset_domain *domain;
	int ret;

	ret = rk_mpp_reset_domain_begin(hw, RK_MPP_RESET_DOMAIN_RESETTING,
					NULL);
	if (ret)
		return ret;

	domain = hw->reset_domain;
	if (epoch)
		*epoch = domain->reset_domain_epoch;
	rk_mpp_hw_invalidate_register_lease(hw, domain->reset_domain_epoch);
	atomic_inc(&hw->reset_pulse_active);
	ret = rk_mpp_reset_domain_assert(hw);
	if (ret)
		goto out_finish;

	fsleep(10);
	ret = rk_mpp_reset_domain_deassert(hw);
out_finish:
	atomic_dec(&hw->reset_pulse_active);
	rk_mpp_reset_domain_finish(hw, ret);

	return ret;
}

/*
 * Bind every device to a stable authority before runtime PM/read-ID. CCU
 * members use their coordinator phandle; coordinators and standalone devices
 * use their own node. Table publication and member publication deliberately
 * use non-nested locks.
 */
static int rk_mpp_hw_init_reset_domain(struct rk_mpp_hw *hw)
{
	struct rk_mpp_service *srv = hw->srv;
	struct device_node *identity = hw->ccu_node ?: hw->dev->of_node;
	struct device_node *identity_ref;
	struct rk_mpp_reset_domain *domain;
	bool added;
	int ret;

	if (WARN_ON_ONCE(!srv || !identity))
		return -EINVAL;
	identity_ref = of_node_get(identity);
	if (!identity_ref)
		return -ENODEV;

	mutex_lock(&srv->hw_lock);
	domain = rk_mpp_reset_domain_get_locked(srv, identity_ref, &added);
	mutex_unlock(&srv->hw_lock);
	if (IS_ERR(domain) || !added)
		of_node_put(identity_ref);

	if (IS_ERR(domain))
		return PTR_ERR(domain);

	ret = rk_mpp_reset_domain_register_member(domain, hw);
	if (ret)
		return ret;

	return devm_add_action_or_reset(hw->dev,
					rk_mpp_reset_domain_unregister_action,
					hw);
}

static void rk_mpp_reset_domains_destroy(struct rk_mpp_service *srv)
{
	u32 i;

	for (i = 0; i < srv->reset_domain_count; i++) {
		struct rk_mpp_reset_domain *domain = &srv->reset_domains[i];

		WARN_ON_ONCE(domain->reset_domain_member_count ||
			     !list_empty(&domain->members));
		of_node_put(domain->node);
		domain->node = NULL;
	}
	srv->reset_domain_count = 0;
}

static int rk_mpp_hw_power_on(struct rk_mpp_hw *hw)
{
	unsigned long flags;
	int ret;

	if (READ_ONCE(hw->terminally_stopped) ||
	    READ_ONCE(hw->terminal_power_drained))
		return -EIO;

	ret = pm_runtime_resume_and_get(hw->dev);
	if (ret < 0)
		return ret;
	if (READ_ONCE(hw->terminally_stopped) ||
	    READ_ONCE(hw->terminal_power_drained)) {
		ret = -EIO;
		goto err_pm_put;
	}

	rk_mpp_hw_apply_clk_rates(hw);

	/*
	 * This deassert is unconditional -- it runs even when the core is
	 * already powered.  rk_mpp_cluster_power_lease_acquire() reaches here
	 * for *sibling* cores holding only the submitting core's run_lock,
	 * while a sibling's own recovery pulses its reset under its own
	 * run_lock; no lock was common to the two, so this deassert could land
	 * inside the pulse's udelay, end it a couple of microseconds in, and
	 * leave the peer's own deassert to no-op.  Its reset then reported
	 * success without the core having been reset, and the job completed as
	 * recovered with the latched error and DMA state still live.
	 *
	 * The domain lock closes that.  A pulse now lands either wholly before
	 * this deassert (and re-asserts afterwards) or wholly after it (a
	 * redundant deassert of an already-deasserted line); both are correct.
	 * Holding it across the contended check as well is what keeps that
	 * counter meaningful as a regression signal -- reset_pulse_active is
	 * only ever set under this same lock, so any non-zero afterwards means
	 * the serialization broke, not that the reader raced the pulse.
	 *
	 * Count the deassert itself too, per core: the expected number of
	 * overlaps is (pulses on this core) x (deasserts on this core per
	 * second) x (pulse width), and without this term a harness has to
	 * guess it from the submit rate, which guesses high because a job
	 * inheriting a coordinator power hold issues none.
	 */
	atomic_inc(&hw->srv->reset_deassert_count);
	rk_mpp_count_core(hw->srv->reset_deassert_core_count, hw);

	ret = rk_mpp_reset_domain_power_deassert(hw);
	if (ret) {
		rk_mpp_hw_handle_reset_failure(hw, ret);
		goto err_pm_put;
	}

	ret = clk_bulk_prepare_enable(hw->num_clks, hw->clks);
	if (ret)
		goto err_pm_put;
	raw_spin_lock_irqsave(&hw->regs_lock, flags);
	hw->regs_live_count++;
	raw_spin_unlock_irqrestore(&hw->regs_lock, flags);
	atomic_inc(&hw->power_count);

	return 0;

err_pm_put:
	pm_runtime_put_sync_suspend(hw->dev);
	return ret;
}

static void rk_mpp_hw_power_off(struct rk_mpp_hw *hw)
{
	unsigned long flags;

	if (atomic_read(&hw->power_count) <= 0)
		return;

	rk_mpp_hw_deactivate_aux_irqs(hw);
	if (atomic_dec_if_positive(&hw->power_count) < 0)
		return;

	/*
	 * Retract the regs-live publication before gating the clocks. The hard
	 * IRQ dispatcher runs the backend handler entirely under regs_lock, so
	 * acquiring it here means no handler is mid-MMIO when they go down.
	 */
	raw_spin_lock_irqsave(&hw->regs_lock, flags);
	if (WARN_ON_ONCE(!hw->regs_live_count))
		hw->regs_live_count = 0;
	else
		hw->regs_live_count--;
	if (!hw->regs_live_count)
		rk_mpp_hw_invalidate_register_lease_locked(hw, hw->register_reset_epoch);
	raw_spin_unlock_irqrestore(&hw->regs_lock, flags);

	clk_bulk_disable_unprepare(hw->num_clks, hw->clks);
	pm_runtime_mark_last_busy(hw->dev);
	pm_runtime_put_autosuspend(hw->dev);
}

static bool rk_mpp_hw_genpd_is_off(struct rk_mpp_hw *hw)
{
	/*
	 * Every supported device is OF-backed. A populated power-domains
	 * phandle is attached by the OF genpd core, so this stored probe-time
	 * predicate distinguishes a real generic domain from an arbitrary
	 * custom dev_pm_domain for which dev_pm_genpd_is_on() also returns
	 * false.
	 */
	if (!hw->genpd_attached)
		return false;

	return !dev_pm_genpd_is_on(hw->dev);
}

/*
 * Every successful power-on owns one clock/runtime-PM reference. Drain those
 * references as cleanup, but accept power as an isolation proof only when the
 * associated generic power domain is physically reported off.
 */
static bool rk_mpp_hw_terminal_drain_power(struct rk_mpp_hw *hw)
{
	unsigned long flags;
	int ret = 0;

	rk_mpp_hw_deactivate_aux_irqs(hw);
	while (atomic_dec_if_positive(&hw->power_count) >= 0) {
		/* Match normal power-off: retract MMIO before gating clocks. */
		raw_spin_lock_irqsave(&hw->regs_lock, flags);
		if (WARN_ON_ONCE(!hw->regs_live_count))
			hw->regs_live_count = 0;
		else
			hw->regs_live_count--;
		if (!hw->regs_live_count)
			rk_mpp_hw_invalidate_register_lease_locked(hw, hw->register_reset_epoch);
		raw_spin_unlock_irqrestore(&hw->regs_lock, flags);
		clk_bulk_disable_unprepare(hw->num_clks, hw->clks);
		ret = pm_runtime_put_sync_suspend(hw->dev);
		if (ret < 0)
			dev_warn_ratelimited(hw->dev,
					     "terminal runtime suspend failed: %d\n",
					     ret);
	}
	WRITE_ONCE(hw->terminal_power_drained, true);

	return rk_mpp_hw_genpd_is_off(hw);
}

static int rk_mpp_hw_terminal_isolate(struct rk_mpp_hw *hw)
{
	bool power_off;
	int dma_ret;

	/*
	 * A completed local proof is permanent: an empty group stays attached,
	 * while a physical power-off has already destroyed coordinator state.
	 * Do not invalidate that proof if a shared genpd is repowered later.
	 */
	if (READ_ONCE(hw->terminally_stopped) &&
	    READ_ONCE(hw->terminal_power_drained))
		return 0;

	dma_ret = rk_mpp_dma_group_isolate(hw, -EIO);
	power_off = rk_mpp_hw_terminal_drain_power(hw);
	/*
	 * A core with an IOMMU group must remain blocked even if its shared
	 * power domain happens to be off now: a sibling or coordinator can
	 * repower that domain later. Physical power-off is a terminal proof
	 * only for coordinator devices which have no DMA group of their own.
	 */
	if ((!hw->dma_group && power_off) ||
	    (hw->dma_group && !dma_ret)) {
		WRITE_ONCE(hw->terminally_stopped, true);
		return 0;
	}

	dev_crit(hw->dev,
		 "cannot prove terminal DMA isolation (IOMMU %d, genpd on)\n",
		 dma_ret);
	return dma_ret == -ENODEV ? -EIO : dma_ret;
}

static bool rk_mpp_hw_disable_irq(struct rk_mpp_hw *hw)
{
	if (!hw->irq_registered || READ_ONCE(hw->recovery_failed))
		return false;

	atomic_inc(&hw->irq_disable_depth);
	disable_irq(hw->irq);
	return true;
}

static bool rk_mpp_hw_disable_irq_nosync(struct rk_mpp_hw *hw)
{
	if (!hw->irq_registered || READ_ONCE(hw->recovery_failed))
		return false;

	atomic_inc(&hw->irq_disable_depth);
	disable_irq_nosync(hw->irq);
	return true;
}

static void rk_mpp_hw_enable_irq(struct rk_mpp_hw *hw, bool disabled)
{
	if (!disabled || READ_ONCE(hw->recovery_failed))
		return;

	atomic_dec(&hw->irq_disable_depth);
	enable_irq(hw->irq);
}

static void rk_mpp_hw_synchronize_hardirq(struct rk_mpp_hw *hw)
{
	if (hw->irq_registered)
		synchronize_hardirq(hw->irq);
}

static void rk_mpp_hw_restore_irq_depth(struct rk_mpp_hw *hw)
{
	while (atomic_read(&hw->irq_disable_depth) > 0) {
		atomic_dec(&hw->irq_disable_depth);
		enable_irq(hw->irq);
	}
}

static void
rk_mpp_recovery_result_init(struct rk_mpp_cluster_recovery_result *result)
{
	memset(result, 0, sizeof(*result));
}

static void
rk_mpp_recovery_result_terminal(struct rk_mpp_cluster_recovery_result *result)
{
	result->reset_effect = RK_MPP_RESET_TERMINALLY_ISOLATED;
	result->quiesced = true;
	result->reusable = false;
}

static int
rk_mpp_hw_reset_active(struct rk_mpp_hw *hw,
		       struct rk_mpp_cluster_recovery_result *result)
{
	int ret;

	if (!hw->resets)
		return 0;

	atomic_inc(&hw->srv->reset_count);
	rk_mpp_count_core(hw->srv->reset_core_count, hw);
	ret = rk_mpp_reset_domain_recovery_pulse(hw, &result->reset_epoch);
	if (!ret) {
		result->reset_effect = RK_MPP_RESET_TRANSLATIONS_LOST;
		result->quiesced = true;
		return 0;
	}

	result->reset_error = ret;
	dev_err_ratelimited(hw->dev, "hardware reset failed: %d\n", ret);
	rk_mpp_hw_handle_reset_failure(hw, ret);
	return ret;
}

static int
rk_mpp_hw_stop_active(struct rk_mpp_hw *hw,
		      struct rk_mpp_cluster_recovery_result *result)
{
	int isolate_ret;
	int ret;

	lockdep_assert_held(&hw->run_lock);
	rk_mpp_recovery_result_init(result);
	if (READ_ONCE(hw->terminally_stopped)) {
		rk_mpp_recovery_result_terminal(result);
		return 0;
	}
	if (READ_ONCE(hw->terminal_power_drained)) {
		isolate_ret = rk_mpp_hw_terminal_isolate(hw);
		result->isolation_error = isolate_ret;
		if (!isolate_ret)
			rk_mpp_recovery_result_terminal(result);
		return isolate_ret;
	}

	rk_mpp_hw_deactivate_aux_irqs(hw);
	if (!hw->resets) {
		ret = -EOPNOTSUPP;
		result->reset_error = ret;
		rk_mpp_hw_handle_reset_failure(hw, ret);
		isolate_ret = rk_mpp_hw_terminal_isolate(hw);
		result->isolation_error = isolate_ret;
		if (!isolate_ret)
			rk_mpp_recovery_result_terminal(result);
		return isolate_ret ?: 0;
	}

	ret = rk_mpp_hw_reset_active(hw, result);
	if (!ret && !hw->match->reset_requires_terminal_isolation)
		return 0;
	if (!ret) {
		/*
		 * AV1 exposes no documented idle handshake proving that its
		 * reset pulse has retired every VCD/AFBC DMA transaction.  Keep
		 * abnormal recovery fail-closed until hardware evidence supplies
		 * such a proof.
		 */
		atomic_inc(&hw->srv->av1_reset_idle_unproven_count);
		rk_mpp_hw_handle_reset_failure(hw, -EOPNOTSUPP);
		isolate_ret = rk_mpp_hw_terminal_isolate(hw);
		result->isolation_error = isolate_ret;
		if (!isolate_ret)
			rk_mpp_recovery_result_terminal(result);
		return isolate_ret;
	}

	isolate_ret = rk_mpp_hw_terminal_isolate(hw);
	result->isolation_error = isolate_ret;
	if (!isolate_ret)
		rk_mpp_recovery_result_terminal(result);
	return isolate_ret ?: 0;
}

static int
rk_mpp_rkvdec2_reset_soft_ccu_job(struct rk_mpp_job *job,
				  struct rk_mpp_cluster_recovery_result *result)
{
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	struct rk_mpp_hw *ccu = rk_mpp_job_resources(job)->rkvdec_ccu;
	u32 core_mask;
	int ret;

	if (!hw)
		return -EINVAL;
	if (!ccu ||
	    !rk_mpp_hw_reg_range_valid(ccu, 0,
				       RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE,
				       sizeof(u32)) ||
	    !rk_mpp_hw_reg_range_valid(ccu, 0,
				       RK_MPP_RKVDEC_CCU_CORE_ERR_BASE,
				       sizeof(u32))) {
		return rk_mpp_hw_stop_and_recover(hw, job, result);
	}

	core_mask = hw->core_mask & RK_MPP_RKVDEC_CCU_CORE_RW_MASK;
	mutex_lock(&ccu->run_lock);
	/* CORE_IDLE/CORE_ERR deregistration writes the coordinator regs. */
	rk_mpp_hw_assert_powered(ccu);
	writel(hw->core_mask,
	       ccu->regs[0] + RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE);
	ret = rk_mpp_hw_stop_and_recover(hw, job, result);
	/*
	 * Reconnect every core whose reset worked, also one an unbind has taken
	 * offline: nothing else does, and a rebind would start it disconnected.
	 */
	if (!ret && !READ_ONCE(hw->recovery_failed) &&
	    result->reset_effect != RK_MPP_RESET_TERMINALLY_ISOLATED) {
		writel(core_mask,
		       ccu->regs[0] + RK_MPP_RKVDEC_CCU_CORE_ERR_BASE);
		writel(core_mask,
		       ccu->regs[0] + RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE);
	}
	mutex_unlock(&ccu->run_lock);

	return ret;
}

/*
 * Stop the core running @job the way its mode needs.
 *
 * Resetting a soft-CCU core behind its coordinator's back leaves the
 * coordinator holding the core registered as work-pending, with whatever
 * CORE_ERR the reset latched.  Link-table release does no coordinator MMIO,
 * so if a sibling job keeps the coordinator powered that state outlives the
 * job, and the next one on this core stalls until its watchdog.  Such a core
 * therefore gets the disconnect / reset / clear-error / reconnect bracket the
 * vendor applies to every soft-CCU core reset.  The job must still own its
 * coordinator power reference, and the caller holds @hw's run_lock.
 */
static int
rk_mpp_hw_stop_job(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
		   struct rk_mpp_cluster_recovery_result *result)
{
	if (rk_mpp_rkvdec2_soft_ccu_enabled(hw))
		return rk_mpp_rkvdec2_reset_soft_ccu_job(job, result);

	return rk_mpp_hw_stop_and_recover(hw, job, result);
}

static int rk_mpp_hw_begin_active_job(struct rk_mpp_hw *hw,
				      struct rk_mpp_job *job,
				      u64 *generation)
{
	unsigned long flags;
	u64 installed_generation = 0;
	int ret = 0;

	lockdep_assert_held(&hw->run_lock);

	if (!rk_mpp_hw_ccu_online(job->session->srv, hw))
		return -ENODEV;

	spin_lock_irqsave(&hw->lock, flags);
	if (!rk_mpp_hw_usable(hw)) {
		ret = -ENODEV;
	} else if (READ_ONCE(job->canceled)) {
		ret = -ECANCELED;
	} else if (rk_mpp_hw_active_job_locked(hw)) {
		ret = -EBUSY;
	} else if (hw->iommu_fault_pending) {
		/*
		 * A provider fault worker owns the idle-looking slot until it
		 * has reset the engine and refreshed the IOMMU.  Admitting a
		 * replacement here could refresh translations under live DMA.
		 */
		ret = -EBUSY;
	} else {
		installed_generation =
			rk_mpp_hw_install_active_locked(hw, job);
		if (!installed_generation) {
			ret = -EINVAL;
		} else {
			hw->iommu_fault_pending = false;
			hw->iommu_fault_generation = 0;
			rk_mpp_hw_clear_irq_record_locked(hw);
		}
	}
	spin_unlock_irqrestore(&hw->lock, flags);
	if (generation)
		*generation = installed_generation;

	return ret;
}

static struct rk_mpp_job *
rk_mpp_activation_claim_job(const struct rk_mpp_activation_claim_token *token)
{
	if (!token || !rk_mpp_activation_ref_valid(&token->ref))
		return NULL;

	return token->ref.activation->job;
}

static bool
rk_mpp_activation_claim_put(struct rk_mpp_activation_claim_token *token)
{
	struct rk_mpp_activation *activation;
	struct rk_mpp_job *job;

	if (!token || !rk_mpp_activation_ref_valid(&token->ref))
		return false;
	activation = token->ref.activation;
	job = rk_mpp_activation_claim_job(token);
	if (!job || activation->generation != token->ref.generation ||
	    activation->transition_reason != token->reason ||
	    !rk_mpp_activation_retirement_released(activation))
		return false;

	if (!rk_mpp_activation_ref_put(&token->ref))
		return false;
	token->reason = RK_MPP_TRANSITION_NONE;

	return true;
}

static bool
rk_mpp_activation_complete_claim(struct rk_mpp_job *job,
				 struct rk_mpp_activation_claim_token *token,
				 int result)
{
	if (!job || job != rk_mpp_activation_claim_job(token) ||
	    !rk_mpp_activation_retirement_released(token->ref.activation))
		return false;
	if (!rk_mpp_job_complete(job, result))
		return false;

	return rk_mpp_activation_claim_put(token);
}

static bool
rk_mpp_activation_finish_terminal_locked(struct rk_mpp_hw *hw,
					 struct rk_mpp_hw *ccu,
	struct rk_mpp_activation_claim_token *token, int core_status,
	const struct rk_mpp_cluster_recovery_result *core, int group_status,
	const struct rk_mpp_cluster_recovery_result *group)
{
	struct rk_mpp_activation *activation;
	struct rk_mpp_job *job;
	bool group_scope = !!group;

	lockdep_assert_held(&hw->run_lock);
	lockdep_assert_held(&hw->lock);
	if (!token || !rk_mpp_activation_ref_valid(&token->ref) || !core)
		return false;
	activation = token->ref.activation;
	job = activation->job;
	if (!job || activation != READ_ONCE(job->current_activation) ||
	    activation->selected_hw != hw || list_empty(&activation->job_link) ||
	    activation->generation != token->ref.generation ||
	    activation->transition_reason != token->reason ||
	    activation->slot_state != RK_MPP_ACTIVATION_CLAIMED ||
	    !rk_mpp_activation_closure_pristine(activation) ||
	    !rk_mpp_activation_ref_empty(&hw->active_ref))
		return false;
	if (group_scope) {
		if (!ccu || group_status || !group->quiesced ||
		    rk_mpp_job_resources(job)->rkvdec_ccu != ccu || READ_ONCE(hw->cluster) !=
						 READ_ONCE(ccu->cluster))
			return false;
		lockdep_assert_held(&ccu->ccu_recovery_lock);
		activation->closure.group.result = *group;
		activation->closure.group.status = group_status;
		activation->closure.group.valid = true;
		activation->closure.core.result = *core;
		activation->closure.core.status = core_status;
		activation->closure.core.valid = true;
		activation->closure.terminal_scope =
			RK_MPP_ACTIVATION_RETIREMENT_CCU_GROUP;
	} else {
		if (core_status || !core->quiesced)
			return false;
		activation->closure.terminal.result = *core;
		activation->closure.terminal.status = core_status;
		activation->closure.terminal.valid = true;
		activation->closure.terminal_scope =
			RK_MPP_ACTIVATION_RETIREMENT_CORE;
	}
	activation->closure.state = RK_MPP_ACTIVATION_CLOSURE_RETIRED;
	activation->slot_state = RK_MPP_ACTIVATION_RETIRED;

	return true;
}

static bool
rk_mpp_activation_finish_terminal(struct rk_mpp_hw *hw,
				  struct rk_mpp_hw *ccu,
				  struct rk_mpp_activation_claim_token *token,
				  int core_status,
				  const struct rk_mpp_cluster_recovery_result *core,
				  int group_status,
				  const struct rk_mpp_cluster_recovery_result *group)
{
	unsigned long flags;
	bool finished;

	lockdep_assert_held(&hw->run_lock);
	spin_lock_irqsave(&hw->lock, flags);
	finished = rk_mpp_activation_finish_terminal_locked(hw, ccu, token,
							    core_status, core,
							    group_status, group);
	spin_unlock_irqrestore(&hw->lock, flags);

	return finished;
}

static bool
rk_mpp_activation_finish_observed_terminal_locked(struct rk_mpp_hw *hw,
						  struct rk_mpp_hw *ccu,
						  struct rk_mpp_activation_claim_token *token,
						  enum rk_mpp_activation_terminal_observation
						  observation,
						  u32 hw_status,
						  bool bus_idle_checked,
						  int bus_idle_status)
{
	struct rk_mpp_activation *activation;
	struct rk_mpp_job *job;

	lockdep_assert_held(&hw->run_lock);
	lockdep_assert_held(&hw->lock);
	if (!token || !rk_mpp_activation_ref_valid(&token->ref) ||
	    observation <= RK_MPP_ACTIVATION_OBSERVATION_NONE ||
	    observation >= RK_MPP_ACTIVATION_OBSERVATION_COUNT)
		return false;
	activation = token->ref.activation;
	job = activation->job;
	if (!job || activation != READ_ONCE(job->current_activation) ||
	    activation->selected_hw != hw || list_empty(&activation->job_link) ||
	    activation->generation != token->ref.generation ||
	    activation->transition_reason != token->reason ||
	    activation->slot_state != RK_MPP_ACTIVATION_CLAIMED ||
	    !rk_mpp_activation_closure_pristine(activation) ||
	    !rk_mpp_activation_ref_empty(&hw->active_ref))
		return false;

	switch (observation) {
	case RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED:
		if (token->reason != RK_MPP_TRANSITION_START_FAILURE || ccu ||
		    hw_status || bus_idle_checked || bus_idle_status)
			return false;
		break;
	case RK_MPP_ACTIVATION_OBSERVATION_IRQ_ACCEPTED:
		if (token->reason != RK_MPP_TRANSITION_IRQ || ccu || !hw_status)
			return false;
		if (job->client_type == RK_MPP_DEVICE_RKVDEC) {
			if (!bus_idle_checked && bus_idle_status != -EOPNOTSUPP)
				return false;
		} else if (bus_idle_checked || bus_idle_status) {
			return false;
		}
		break;
	case RK_MPP_ACTIVATION_OBSERVATION_CCU_DONE_ACCEPTED:
		if (token->reason != RK_MPP_TRANSITION_CCU_DONE || !hw_status ||
		    !ccu || rk_mpp_job_resources(job)->rkvdec_ccu != ccu ||
		    READ_ONCE(hw->cluster) != READ_ONCE(ccu->cluster) ||
		    (!bus_idle_checked && bus_idle_status != -EOPNOTSUPP))
			return false;
		lockdep_assert_held(&ccu->ccu_recovery_lock);
		break;
	default:
		return false;
	}

	activation->closure.observation.kind = observation;
	activation->closure.observation.hw_status = hw_status;
	activation->closure.observation.bus_idle_status = bus_idle_status;
	activation->closure.observation.bus_idle_checked = bus_idle_checked;
	activation->closure.observation.valid = true;
	activation->closure.state = RK_MPP_ACTIVATION_CLOSURE_RETIRED;
	activation->slot_state = RK_MPP_ACTIVATION_RETIRED;

	return true;
}

static bool
rk_mpp_activation_finish_observed_terminal(struct rk_mpp_hw *hw,
					   struct rk_mpp_hw *ccu,
					   struct rk_mpp_activation_claim_token *token,
					   enum rk_mpp_activation_terminal_observation observation,
					   u32 hw_status,
					   bool bus_idle_checked,
					   int bus_idle_status)
{
	unsigned long flags;
	bool finished;

	lockdep_assert_held(&hw->run_lock);
	spin_lock_irqsave(&hw->lock, flags);
	finished =
		rk_mpp_activation_finish_observed_terminal_locked(hw, ccu, token,
								  observation,
								  hw_status,
								  bus_idle_checked,
								  bus_idle_status);
	spin_unlock_irqrestore(&hw->lock, flags);

	return finished;
}

/*
 * Park an activation whose DMA was never proved stopped.  The list takes over
 * the caller's reference and nothing drops it: the job, its imports and its
 * core stay retained until reboot.
 */
static void
rk_mpp_activation_quarantine_locked(struct rk_mpp_service *srv,
				    struct rk_mpp_activation_ref *ref,
				    enum rk_mpp_activation_transition_reason reason)
{
	struct rk_mpp_activation *activation = ref->activation;

	lockdep_assert_held(&srv->quarantine_lock);
	activation->closure.state = RK_MPP_ACTIVATION_CLOSURE_QUARANTINED;
	activation->slot_state = RK_MPP_ACTIVATION_QUARANTINED;
	activation->resource_state = RK_MPP_ACTIVATION_RESOURCES_QUARANTINED;
	activation->transition_reason = reason;
	if (list_empty(&activation->quarantine_link)) {
		list_add_tail(&activation->quarantine_link,
			      &srv->quarantined_activations);
		atomic_inc(&srv->quarantine_count);
	}
	memset(ref, 0, sizeof(*ref));
}

static bool
rk_mpp_activation_claim_quarantine(struct rk_mpp_hw *hw,
				   struct rk_mpp_hw *ccu,
				   struct rk_mpp_activation_claim_token *token,
				   int quarantine_error,
				   int core_status,
				   const struct rk_mpp_cluster_recovery_result *core,
				   int group_status,
				   const struct rk_mpp_cluster_recovery_result *group)
{
	struct rk_mpp_activation *activation;
	struct rk_mpp_job *job;
	struct rk_mpp_hw *owned_ccu;
	struct rk_mpp_service *srv = hw->srv;
	unsigned long flags;
	bool group_scope;
	int error;

	lockdep_assert_held(&hw->run_lock);
	if (!token || !rk_mpp_activation_ref_valid(&token->ref) ||
	    token->reason <= RK_MPP_TRANSITION_NONE ||
	    token->reason >= RK_MPP_TRANSITION_RETRY_REPLACED)
		return false;
	activation = token->ref.activation;
	job = activation->job;
	if (!job || list_empty(&activation->job_link))
		return false;
	owned_ccu = rk_mpp_job_resources(job)->rkvdec_ccu;
	group_scope = ccu && ccu == owned_ccu &&
		READ_ONCE(hw->cluster) == READ_ONCE(ccu->cluster);
	if (group_scope)
		lockdep_assert_held(&ccu->ccu_recovery_lock);
	error = quarantine_error ?: core_status ?: group_status ?: -EUCLEAN;

	mutex_lock(&srv->quarantine_lock);
	spin_lock_irqsave(&hw->lock, flags);
	if (rk_mpp_activation_closure_pristine(activation)) {
		if (group_scope) {
			if (group) {
				activation->closure.group.result = *group;
				activation->closure.group.status = group_status;
				activation->closure.group.valid = true;
			}
			if (core) {
				activation->closure.core.result = *core;
				activation->closure.core.status = core_status;
				activation->closure.core.valid = true;
			}
			activation->closure.terminal_scope =
				RK_MPP_ACTIVATION_RETIREMENT_CCU_GROUP;
		} else if (core) {
			activation->closure.terminal.result = *core;
			activation->closure.terminal.status = core_status;
			activation->closure.terminal.valid = true;
			activation->closure.terminal_scope =
				RK_MPP_ACTIVATION_RETIREMENT_CORE;
		}
	}
	rk_mpp_activation_quarantine_locked(srv, &token->ref, token->reason);
	token->reason = RK_MPP_TRANSITION_NONE;
	spin_unlock_irqrestore(&hw->lock, flags);
	mutex_unlock(&srv->quarantine_lock);

	rk_mpp_hw_handle_reset_failure(hw, error);
	if (owned_ccu && owned_ccu != hw)
		rk_mpp_hw_handle_reset_failure(owned_ccu, error);

	return true;
}

static bool
rk_mpp_hw_restore_or_quarantine(struct rk_mpp_hw *hw,
				struct rk_mpp_hw *ccu,
				struct rk_mpp_activation_claim_token *token,
				bool force_iommu_fault, int quarantine_error,
				int core_status,
				const struct rk_mpp_cluster_recovery_result *core,
				int group_status,
				const struct rk_mpp_cluster_recovery_result *group)
{
	unsigned long flags;
	bool restored;

	lockdep_assert_held(&hw->run_lock);
	spin_lock_irqsave(&hw->lock, flags);
	restored = rk_mpp_hw_restore_active_locked(hw, token);
	if (restored) {
		rk_mpp_hw_clear_irq_record_locked(hw);
		if (force_iommu_fault)
			hw->iommu_fault_pending = true;
		if (hw->iommu_fault_pending)
			hw->iommu_fault_generation =
				rk_mpp_hw_active_generation_locked(hw);
	}
	spin_unlock_irqrestore(&hw->lock, flags);
	if (restored)
		return true;

	WARN_ON_ONCE(!rk_mpp_activation_claim_quarantine(hw, ccu, token,
							 quarantine_error,
							 core_status, core,
							 group_status, group));
	return false;
}

/*
 * A quarantined activation may still have live DMA on its core.  That DMA can
 * reach only what the core shares with its cluster and its IOMMU group, so
 * those devices must stay bound with it; every other one may go.
 */
static bool
rk_mpp_activation_involves_hw(const struct rk_mpp_activation *activation,
			      const struct rk_mpp_hw *hw)
{
	const struct rk_mpp_hw *owner = activation->selected_hw;

	if (activation->resources.rkvdec_ccu == hw || !owner || owner == hw)
		return true;

	return (hw->cluster && READ_ONCE(owner->cluster) == hw->cluster) ||
	       (hw->dma_group && READ_ONCE(owner->dma_group) == hw->dma_group);
}

static bool rk_mpp_hw_has_quarantined_activation(struct rk_mpp_hw *hw)
{
	struct rk_mpp_service *srv = hw->srv;
	struct rk_mpp_activation *activation;
	bool found = false;

	mutex_lock(&srv->quarantine_lock);
	list_for_each_entry(activation, &srv->quarantined_activations,
			    quarantine_link) {
		if (rk_mpp_activation_involves_hw(activation, hw)) {
			found = true;
			break;
		}
	}
	mutex_unlock(&srv->quarantine_lock);

	return found;
}

static bool rk_mpp_hw_clear_active_job(struct rk_mpp_hw *hw,
				       struct rk_mpp_job *job,
				       enum rk_mpp_activation_transition_reason reason,
				       u32 *irq_status,
				       struct rk_mpp_activation_claim_token *token)
{
	struct rk_mpp_activation *activation;
	unsigned long flags;
	bool cleared = false;

	if (!token)
		return false;
	spin_lock_irqsave(&hw->lock, flags);
	activation = rk_mpp_hw_claim_active_locked(hw, job->current_activation, 0,
						   reason, token);
	if (activation) {
		if (irq_status)
			*irq_status = hw->irq_status;
		rk_mpp_hw_clear_irq_record_locked(hw);
		cleared = true;
	}
	spin_unlock_irqrestore(&hw->lock, flags);

	if (cleared)
		rk_mpp_hw_cancel_timeout(hw);

	return cleared;
}

static struct rk_mpp_job *
rk_mpp_hw_take_active_job(struct rk_mpp_hw *hw,
			  enum rk_mpp_activation_transition_reason reason,
			  u32 *irq_status,
			  struct rk_mpp_activation_claim_token *token)
{
	struct rk_mpp_activation *activation;
	unsigned long flags;

	spin_lock_irqsave(&hw->lock, flags);
	if (irq_status)
		*irq_status = hw->irq_status;
	activation = rk_mpp_hw_claim_active_locked(hw, NULL, 0, reason, token);
	rk_mpp_hw_clear_irq_record_locked(hw);
	spin_unlock_irqrestore(&hw->lock, flags);

	return rk_mpp_activation_job(activation);
}

static struct rk_mpp_job *
rk_mpp_hw_take_irq_job(struct rk_mpp_hw *hw, u32 *irq_status,
		       bool *fault_pending,
		       struct rk_mpp_activation_claim_token *token)
{
	struct rk_mpp_activation *activation = NULL;
	unsigned long regs_flags;
	unsigned long flags;
	bool lease_current;
	bool pending;

	raw_spin_lock_irqsave(&hw->regs_lock, regs_flags);
	spin_lock_irqsave(&hw->lock, flags);
	pending = hw->iommu_fault_pending;
	if (!pending) {
		lease_current = rk_mpp_hw_irq_record_current_locked(hw);
		if (irq_status)
			*irq_status = lease_current ? hw->irq_status : 0;
		if (lease_current)
			activation = rk_mpp_hw_claim_active_locked(hw, NULL, 0,
								   RK_MPP_TRANSITION_IRQ,
								   token);
		rk_mpp_hw_clear_irq_record_locked(hw);
	}
	spin_unlock_irqrestore(&hw->lock, flags);
	raw_spin_unlock_irqrestore(&hw->regs_lock, regs_flags);

	if (fault_pending)
		*fault_pending = pending;

	return rk_mpp_activation_job(activation);
}

static struct rk_mpp_job *
rk_mpp_hw_peek_irq_job(struct rk_mpp_hw *hw, u32 *irq_status,
		       u64 *generation, bool *fault_pending)
{
	struct rk_mpp_job *job = NULL;
	unsigned long regs_flags;
	unsigned long flags;
	bool lease_current;

	lockdep_assert_held(&hw->run_lock);
	raw_spin_lock_irqsave(&hw->regs_lock, regs_flags);
	spin_lock_irqsave(&hw->lock, flags);
	lease_current = rk_mpp_hw_irq_record_current_locked(hw);
	if (irq_status)
		*irq_status = lease_current ? hw->irq_status : 0;
	if (generation)
		*generation = rk_mpp_hw_active_generation_locked(hw);
	if (fault_pending)
		*fault_pending = hw->iommu_fault_pending;
	if (lease_current && !hw->iommu_fault_pending)
		job = rk_mpp_hw_active_job_locked(hw);
	spin_unlock_irqrestore(&hw->lock, flags);
	raw_spin_unlock_irqrestore(&hw->regs_lock, regs_flags);

	return job;
}

static bool rk_mpp_hw_take_active_if(struct rk_mpp_hw *hw,
				     struct rk_mpp_job *match,
				     u32 *irq_status,
				     struct rk_mpp_activation_claim_token *token)
{
	unsigned long flags;
	bool taken = false;

	spin_lock_irqsave(&hw->lock, flags);
	if (rk_mpp_hw_claim_active_locked(hw, match->current_activation, 0,
					  RK_MPP_TRANSITION_CCU_DONE, token)) {
		if (irq_status)
			*irq_status = hw->irq_status;
		rk_mpp_hw_clear_irq_record_locked(hw);
		taken = true;
	}
	spin_unlock_irqrestore(&hw->lock, flags);

	return taken;
}

static bool
rk_mpp_hw_take_active_if_generation(struct rk_mpp_hw *hw,
				    const struct rk_mpp_activation_ref *match,
				    u32 *irq_status,
				    struct rk_mpp_activation_claim_token *token)
{
	struct rk_mpp_activation *activation;
	unsigned long flags;
	bool taken = false;

	spin_lock_irqsave(&hw->lock, flags);
	activation = rk_mpp_activation_ref_valid(match) ?
		rk_mpp_hw_claim_active_locked(hw, match->activation,
					      match->generation,
					      RK_MPP_TRANSITION_TIMEOUT,
					      token) : NULL;
	if (activation) {
		if (irq_status)
			*irq_status = hw->irq_status;
		rk_mpp_hw_clear_irq_record_locked(hw);
		taken = true;
	}
	spin_unlock_irqrestore(&hw->lock, flags);

	return taken;
}

static bool
rk_mpp_hw_take_timeout_ref(struct rk_mpp_hw *hw,
			   struct rk_mpp_activation_ref *ref)
{
	unsigned long flags;
	bool taken;

	if (!rk_mpp_activation_ref_empty(ref))
		return false;
	spin_lock_irqsave(&hw->lock, flags);
	taken = rk_mpp_activation_ref_empty(&hw->timeout_ref) ? false :
		rk_mpp_activation_ref_move(ref, &hw->timeout_ref);
	spin_unlock_irqrestore(&hw->lock, flags);

	return taken;
}

static void rk_mpp_hw_cancel_timeout(struct rk_mpp_hw *hw)
{
	struct rk_mpp_activation_ref ref = {};

	cancel_delayed_work(&hw->timeout_work);
	if (rk_mpp_hw_take_timeout_ref(hw, &ref))
		WARN_ON_ONCE(!rk_mpp_activation_ref_put(&ref));
}

static void rk_mpp_hw_cancel_timeout_sync(struct rk_mpp_hw *hw)
{
	struct rk_mpp_activation_ref ref = {};

	cancel_delayed_work_sync(&hw->timeout_work);
	if (rk_mpp_hw_take_timeout_ref(hw, &ref))
		WARN_ON_ONCE(!rk_mpp_activation_ref_put(&ref));
}

static bool rk_mpp_hw_mark_iommu_fault(struct rk_mpp_hw *hw)
{
	struct rk_mpp_job *active;
	unsigned long flags;
	u64 generation;
	bool marked = false;

	spin_lock_irqsave(&hw->lock, flags);
	active = rk_mpp_hw_active_job_locked(hw);
	generation = rk_mpp_hw_active_generation_locked(hw);
	if (!hw->iommu_fault_pending &&
	    (active || hw->iommu_provider == RK_MPP_IOMMU_VSI)) {
		hw->iommu_fault_pending = true;
		hw->iommu_fault_generation = active ? generation : 0;
		if (!active && hw->srv)
			atomic_inc(&hw->srv->iommu_idle_fault_count);
		marked = true;
	}
	spin_unlock_irqrestore(&hw->lock, flags);

	return marked;
}

static struct rk_mpp_job *
rk_mpp_hw_take_iommu_fault_job(struct rk_mpp_hw *hw, bool *consumed,
			       struct rk_mpp_activation_claim_token *token)
{
	struct rk_mpp_activation *activation = NULL;
	unsigned long flags;
	u64 generation;

	spin_lock_irqsave(&hw->lock, flags);
	if (consumed)
		*consumed = hw->iommu_fault_pending;
	generation = hw->iommu_fault_generation;
	hw->iommu_fault_pending = false;
	hw->iommu_fault_generation = 0;
	if (generation)
		activation = rk_mpp_hw_claim_active_locked(hw, NULL, generation,
							   RK_MPP_TRANSITION_IOMMU_FAULT,
							   token);
	if (activation)
		rk_mpp_hw_clear_irq_record_locked(hw);
	spin_unlock_irqrestore(&hw->lock, flags);

	return rk_mpp_activation_job(activation);
}

static bool
rk_mpp_hw_active_retry_matches_locked(struct rk_mpp_hw *hw,
				      struct rk_mpp_job *job,
				      struct rk_mpp_activation *old)
{
	struct rk_mpp_session *session = job->session;

	lockdep_assert_held(&session->lock);
	lockdep_assert_held(&session->srv->sched_lock);
	lockdep_assert_held(&hw->lock);

	return old && old == READ_ONCE(job->current_activation) &&
	       rk_mpp_activation_ref_valid(&hw->active_ref) &&
	       old == hw->active_ref.activation &&
	       old->generation == hw->active_ref.generation &&
	       old->job == job && old->selected_hw == hw && old->generation &&
	       old->slot_state == RK_MPP_ACTIVATION_SLOTTED &&
	       old->transition_reason == RK_MPP_TRANSITION_NONE &&
	       session->rkvdec_dispatch_owner == old;
}

static bool rk_mpp_hw_active_retry_ready(struct rk_mpp_hw *hw,
					 struct rk_mpp_job *job,
					 struct rk_mpp_activation *old)
{
	struct rk_mpp_session *session = job->session;
	struct rk_mpp_service *srv = session->srv;
	unsigned long flags;
	bool ready;

	lockdep_assert_held(&hw->run_lock);
	mutex_lock(&session->lock);
	mutex_lock(&srv->sched_lock);
	spin_lock_irqsave(&hw->lock, flags);
	ready = rk_mpp_hw_active_retry_matches_locked(hw, job, old);
	spin_unlock_irqrestore(&hw->lock, flags);
	mutex_unlock(&srv->sched_lock);
	mutex_unlock(&session->lock);

	return ready;
}

static bool
rk_mpp_hw_commit_active_retry(struct rk_mpp_hw *hw,
			      struct rk_mpp_job *job,
			      struct rk_mpp_activation *old,
			      struct rk_mpp_activation *successor,
			      const struct rk_mpp_cluster_recovery_result *group,
			      struct rk_mpp_activation_retry_token *token)
{
	struct rk_mpp_activation_ref successor_ref = {};
	struct rk_mpp_session *session = job->session;
	struct rk_mpp_service *srv = session->srv;
	struct rk_mpp_hw *ccu = rk_mpp_job_resources(job)->rkvdec_ccu;
	unsigned long ccu_flags;
	bool dispatch_moved = false;
	bool committed = false;
	bool put_hw = false;
	u64 generation;

	lockdep_assert_held(&hw->run_lock);
	mutex_lock(&session->lock);
	mutex_lock(&srv->sched_lock);
	if (WARN_ON_ONCE(!ccu || ccu == hw))
		goto unlock_mutexes;
	/*
	 * Coordinator list walkers resolve the job's current activation while
	 * holding ccu->lock.  Hold that lock across the resource/current handoff
	 * so they observe either the complete predecessor or successor record.
	 */
	spin_lock_irqsave(&ccu->lock, ccu_flags);
	spin_lock_nested(&hw->lock, SINGLE_DEPTH_NESTING);
	if (!rk_mpp_hw_active_retry_matches_locked(hw, job, old) ||
	    !successor || successor->job != job || !group || !token ||
	    !rk_mpp_activation_ref_empty(&token->ref) || !group->quiesced ||
	    !group->reusable ||
	    successor->selected_hw ||
	    !list_empty(&successor->job_link) ||
	    successor->slot_state != RK_MPP_ACTIVATION_UNINSTALLED ||
	    old->resource_state != RK_MPP_ACTIVATION_RESOURCES_OWNED ||
	    successor->resource_state !=
		    RK_MPP_ACTIVATION_RESOURCES_PRISTINE ||
	    memchr_inv(&successor->resources, 0,
		       sizeof(successor->resources)) ||
	    successor->transition_reason != RK_MPP_TRANSITION_NONE ||
	    successor->generation || successor->watchdog_deadline ||
	    successor->watchdog_deadline_valid ||
	    !rk_mpp_activation_closure_pristine(old) ||
	    !rk_mpp_activation_closure_pristine(successor))
		goto unlock;

	rk_mpp_hw_get(hw);
	successor->selected_hw = hw;
	dispatch_moved =
		rk_mpp_dispatch_lease_transfer_locked(job, old, successor);
	if (!dispatch_moved)
		goto rollback_hw;
	generation = rk_mpp_activation_install_locked(hw, successor);
	if (!generation)
		goto rollback_dispatch;
	if (!rk_mpp_activation_ref_get(&successor_ref, successor))
		goto rollback_install;
	if (!rk_mpp_activation_ref_move(&token->ref, &hw->active_ref))
		goto rollback_successor_ref;
	if (!rk_mpp_activation_ref_move(&hw->active_ref, &successor_ref)) {
		WARN_ON_ONCE(!rk_mpp_activation_ref_move(&hw->active_ref,
							 &token->ref));
		goto rollback_successor_ref;
	}

	old->closure.group.result = *group;
	old->closure.group.status = 0;
	old->closure.group.valid = true;
	old->closure.state = RK_MPP_ACTIVATION_CLOSURE_PENDING;
	old->slot_state = RK_MPP_ACTIVATION_SUPERSEDED;
	successor->resources = old->resources;
	memset(&old->resources, 0, sizeof(old->resources));
	old->resource_state = RK_MPP_ACTIVATION_RESOURCES_HANDED_OFF;
	successor->resource_state = RK_MPP_ACTIVATION_RESOURCES_OWNED;
	old->transition_reason = RK_MPP_TRANSITION_RETRY_REPLACED;
	list_add_tail(&successor->job_link, &job->activations);
	WRITE_ONCE(job->current_activation, successor);
	rk_mpp_hw_clear_irq_record_locked(hw);
	hw->iommu_fault_pending = false;
	hw->iommu_fault_generation = 0;
	committed = true;
	goto unlock;

rollback_successor_ref:
	WARN_ON_ONCE(rk_mpp_activation_ref_empty(&successor_ref));
rollback_install:
	successor->slot_state = RK_MPP_ACTIVATION_UNINSTALLED;
	successor->resource_state = RK_MPP_ACTIVATION_RESOURCES_PRISTINE;
	successor->transition_reason = RK_MPP_TRANSITION_NONE;
	successor->generation = 0;
	successor->watchdog_deadline = 0;
	successor->watchdog_deadline_valid = false;
rollback_dispatch:
	WARN_ON_ONCE(!rk_mpp_dispatch_lease_transfer_locked(job, successor,
							    old));
rollback_hw:
	successor->selected_hw = NULL;
	put_hw = true;
unlock:
	spin_unlock(&hw->lock);
	spin_unlock_irqrestore(&ccu->lock, ccu_flags);
unlock_mutexes:
	mutex_unlock(&srv->sched_lock);
	mutex_unlock(&session->lock);
	if (!rk_mpp_activation_ref_empty(&successor_ref))
		WARN_ON_ONCE(!rk_mpp_activation_ref_put(&successor_ref));
	if (put_hw)
		rk_mpp_hw_put(hw);

	return committed;
}

static bool
rk_mpp_activation_finish_retry_locked(struct rk_mpp_hw *hw,
				      struct rk_mpp_activation_retry_token *token,
				      int status,
				      const struct rk_mpp_cluster_recovery_result *core)
{
	struct rk_mpp_activation *old = token ? token->ref.activation : NULL;
	struct rk_mpp_job *job = old ? old->job : NULL;

	lockdep_assert_held(&hw->lock);
	if (!job || !core || !rk_mpp_activation_ref_valid(&token->ref) ||
	    old->generation != token->ref.generation ||
	    old->selected_hw != hw || list_empty(&old->job_link) ||
	    old == READ_ONCE(job->current_activation) ||
	    old == rk_mpp_hw_active_activation_locked(hw) ||
	    old->slot_state != RK_MPP_ACTIVATION_SUPERSEDED ||
	    old->transition_reason != RK_MPP_TRANSITION_RETRY_REPLACED ||
	    old->closure.state != RK_MPP_ACTIVATION_CLOSURE_PENDING ||
	    !old->closure.group.valid || old->closure.group.status ||
	    !old->closure.group.result.quiesced ||
	    !old->closure.group.result.reusable || old->closure.core.valid)
		return false;

	old->closure.core.result = *core;
	old->closure.core.status = status;
	old->closure.core.valid = true;
	old->closure.state = RK_MPP_ACTIVATION_CLOSURE_RETIRED;

	return true;
}

static bool
rk_mpp_activation_retry_quarantine(struct rk_mpp_hw *hw,
				   struct rk_mpp_activation_retry_token *token,
				   int status,
				   const struct rk_mpp_cluster_recovery_result *core)
{
	struct rk_mpp_activation *activation;
	struct rk_mpp_job *job;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_service *srv = hw->srv;
	unsigned long flags;
	int error = status ?: -EUCLEAN;

	lockdep_assert_held(&hw->run_lock);
	if (!token || !rk_mpp_activation_ref_valid(&token->ref))
		return false;
	activation = token->ref.activation;
	job = activation->job;
	ccu = rk_mpp_job_resources(job)->rkvdec_ccu;
	if (ccu)
		lockdep_assert_held(&ccu->ccu_recovery_lock);

	mutex_lock(&srv->quarantine_lock);
	spin_lock_irqsave(&hw->lock, flags);
	if (core && !activation->closure.core.valid) {
		activation->closure.core.result = *core;
		activation->closure.core.status = status;
		activation->closure.core.valid = true;
	}
	rk_mpp_activation_quarantine_locked(srv, &token->ref,
					    RK_MPP_TRANSITION_RETRY_REPLACED);
	spin_unlock_irqrestore(&hw->lock, flags);
	mutex_unlock(&srv->quarantine_lock);

	rk_mpp_hw_handle_reset_failure(hw, error);
	if (ccu && ccu != hw)
		rk_mpp_hw_handle_reset_failure(ccu, error);

	return true;
}

static bool
rk_mpp_activation_finish_retry(struct rk_mpp_hw *hw,
			       struct rk_mpp_activation_retry_token *token,
			       int status,
			       const struct rk_mpp_cluster_recovery_result *core)
{
	struct rk_mpp_activation *activation;
	struct rk_mpp_session *session;
	struct rk_mpp_hw *selected_hw = NULL;
	unsigned long flags;
	bool finished;

	if (!token || !rk_mpp_activation_ref_valid(&token->ref))
		return false;
	activation = token->ref.activation;
	session = activation->job->session;
	lockdep_assert_held(&hw->run_lock);
	mutex_lock(&session->lock);
	spin_lock_irqsave(&hw->lock, flags);
	finished = rk_mpp_activation_finish_retry_locked(hw, token, status,
							 core);
	spin_unlock_irqrestore(&hw->lock, flags);
	if (finished)
		finished = rk_mpp_activation_take_selected_hw_locked(activation, hw,
								     &selected_hw);
	mutex_unlock(&session->lock);
	if (finished) {
		rk_mpp_hw_put(selected_hw);
		WARN_ON_ONCE(!rk_mpp_activation_ref_put(&token->ref));
		return true;
	}
	WARN_ON_ONCE(!rk_mpp_activation_retry_quarantine(hw, token, status,
							 core));

	return false;
}

/*
 * Put the MMU serving @hw back into translation after @hw's reset. The reset
 * pulses the block that embeds the MMU, so this has to be a per-device
 * reprogram of directory address, fault interrupts and paging; a domain-wide
 * IOTLB flush restores none of those and cannot fail. The Rockchip restore
 * replays the provider's enable sequence, so its callers hold dma_group_lock
 * to keep the group-wide isolation attach out.
 *
 * That sequence takes the MMU through paging off, which is bypass on this IP,
 * so it may run only behind a reset this driver issued on @hw (@core_reset):
 * the pulse is what proves the core's DMA stopped, and what makes a reprogram
 * necessary. A refresh that no reset of @hw precedes keeps the flush. Whoever
 * retired the job in that case either reset and restored the core or never
 * started it, and in HARD-CCU mode the coordinator may already be running a
 * peer's descriptor on the core.
 *
 * Only a reset issued by this driver is followed by the restore. A core that
 * resets itself on a status its backend does not treat as an error, as RKVDEC2
 * does for a bus error outside err_mask, completes its job without a reset
 * pulse and so without a restore. Whether such a self-reset reaches the MMU
 * is not known.
 */
static int
__rk_mpp_hw_refresh_iommu(struct rk_mpp_hw *hw, struct rk_mpp_service *srv,
			  bool core_reset)
{
	int ret = 0;

	if (!hw->iommu_domain)
		return 0;

	switch (hw->iommu_provider) {
	case RK_MPP_IOMMU_VSI:
		ret = vsi_iommu_refresh(hw->dev);
		break;
	case RK_MPP_IOMMU_ROCKCHIP:
		if (core_reset) {
			ret = rockchip_iommu_restore(hw->dev);
			break;
		}
		fallthrough;
	default:
		iommu_flush_iotlb_all(hw->iommu_domain);
		break;
	}
	if (ret)
		return ret;
	if (srv)
		atomic_inc(&srv->iommu_refresh_count);

	return 0;
}

static int rk_mpp_hw_refresh_iommu(struct rk_mpp_hw *hw,
				   struct rk_mpp_job *job, bool core_reset)
{
	struct rk_mpp_service *srv = job && job->session ?
					     job->session->srv : hw->srv;
	int ret = 0;

	lockdep_assert_held(&hw->run_lock);
	if (READ_ONCE(hw->terminally_stopped) ||
	    READ_ONCE(hw->terminal_power_drained))
		return 0;
	if (!core_reset || hw->iommu_provider != RK_MPP_IOMMU_ROCKCHIP)
		return __rk_mpp_hw_refresh_iommu(hw, srv, core_reset);

	/*
	 * A sibling sharing this core's IOMMU group can attach the isolation
	 * domain to every member while holding only dma_group_lock, which
	 * reprograms this core's MMU too. Never interleave the restore with
	 * that attach; once it has run there is nothing left to restore.
	 */
	mutex_lock(&hw->srv->dma_group_lock);
	if (!READ_ONCE(hw->terminally_stopped))
		ret = __rk_mpp_hw_refresh_iommu(hw, srv, true);
	mutex_unlock(&hw->srv->dma_group_lock);

	return ret;
}

static int
rk_mpp_cluster_dma_set_add(struct rk_mpp_cluster_dma_set *set,
			   struct rk_mpp_hw *hw)
{
	struct rk_mpp_dma_group *group = READ_ONCE(hw->dma_group);
	struct iommu_domain *domain = READ_ONCE(hw->iommu_domain);
	u32 i;

	if (!domain)
		return group ? -EXDEV : 0;
	if (!group || READ_ONCE(group->dma_domain) != domain)
		return -EXDEV;

	for (i = 0; i < set->count; i++) {
		if (set->groups[i] != group)
			continue;
		if (set->owners[i]->iommu_provider != hw->iommu_provider)
			return -EXDEV;
		return 0;
	}
	if (WARN_ON_ONCE(set->count >= ARRAY_SIZE(set->groups)))
		return -E2BIG;

	set->groups[set->count] = group;
	set->owners[set->count] = hw;
	set->count++;

	return 0;
}

static int
rk_mpp_cluster_collect_dma(const struct rk_mpp_cluster_reset_request *request,
			   struct rk_mpp_cluster_dma_set *set)
{
	int ret;
	u32 i;

	lockdep_assert_held(&request->ccu->ccu_recovery_lock);
	lockdep_assert_held(&request->ccu->run_lock);
	memset(set, 0, sizeof(*set));

	ret = rk_mpp_cluster_dma_set_add(set, request->ccu);
	if (ret)
		return ret;
	for (i = 0; i < request->count; i++) {
		ret = rk_mpp_cluster_dma_set_add(set, request->cores[i].hw);
		if (ret)
			return ret;
	}

	return 0;
}

/*
 * Refresh every reset participant attached to @group. The members share one
 * domain, but each one's MMU was reset with its own core and has to be
 * reprogrammed individually; refreshing the group owner alone leaves its
 * siblings without translation. The group still counts as one refresh.
 */
static int
rk_mpp_cluster_refresh_dma_group(const struct rk_mpp_cluster_reset_request *request,
				 const struct rk_mpp_dma_group *group,
				 struct rk_mpp_hw *owner,
				 struct rk_mpp_hw **failed_hw)
{
	int ret;
	u32 i;

	lockdep_assert_held(&owner->srv->dma_group_lock);
	ret = __rk_mpp_hw_refresh_iommu(owner, owner->srv, true);
	if (ret) {
		*failed_hw = owner;
		return ret;
	}
	for (i = 0; i < request->count; i++) {
		struct rk_mpp_hw *hw = request->cores[i].hw;

		if (hw == owner || READ_ONCE(hw->dma_group) != group)
			continue;
		ret = __rk_mpp_hw_refresh_iommu(hw, NULL, true);
		if (ret) {
			*failed_hw = hw;
			return ret;
		}
	}

	return 0;
}

static int
rk_mpp_cluster_refresh_dma(const struct rk_mpp_cluster_reset_request *request,
			   const struct rk_mpp_cluster_dma_set *set,
			   struct rk_mpp_cluster_recovery_result *result,
			   struct rk_mpp_hw **failed_hw)
{
	u32 i;

	lockdep_assert_held(&request->ccu->ccu_recovery_lock);
	lockdep_assert_held(&request->ccu->run_lock);
	*failed_hw = NULL;

	for (i = 0; i < set->count; i++) {
		struct rk_mpp_dma_group *group = set->groups[i];
		struct rk_mpp_hw *owner = set->owners[i];
		int ret;

		mutex_lock(&owner->srv->dma_group_lock);
		if (READ_ONCE(owner->dma_group) != group ||
		    READ_ONCE(owner->iommu_domain) !=
			    READ_ONCE(group->dma_domain) ||
		    READ_ONCE(group->isolated) ||
		    READ_ONCE(owner->terminally_stopped) ||
		    READ_ONCE(owner->terminal_power_drained)) {
			mutex_unlock(&owner->srv->dma_group_lock);
			*failed_hw = owner;
			return -EIO;
		}
		if (owner->dev &&
		    iommu_get_domain_for_dev(owner->dev) != group->dma_domain) {
			mutex_unlock(&owner->srv->dma_group_lock);
			*failed_hw = owner;
			return -EBUSY;
		}

		ret = rk_mpp_cluster_refresh_dma_group(request, group, owner,
						       failed_hw);
		mutex_unlock(&owner->srv->dma_group_lock);
		if (ret)
			return ret;
		result->dma_group_refresh_count++;
	}

	return 0;
}

static u32
rk_mpp_cluster_isolated_dma_count(const struct rk_mpp_cluster_dma_set *set)
{
	u32 count = 0;
	u32 i;

	for (i = 0; i < set->count; i++) {
		if (READ_ONCE(set->groups[i]->isolated))
			count++;
	}

	return count;
}

static bool
rk_mpp_cluster_reset_usable(const struct rk_mpp_cluster_reset_request *request)
{
	u32 i;

	if (!rk_mpp_hw_usable(request->ccu))
		return false;
	for (i = 0; i < request->count; i++) {
		if (!rk_mpp_hw_usable(request->cores[i].hw))
			return false;
	}

	return true;
}

/*
 * Complete the DMA side of one reset before any caller may report the core as
 * reusable. A failed refresh permanently closes admission and attempts
 * terminal isolation, but a successful physical reset remains sufficient to
 * retire the current job even when that final isolation proof also fails.
 * @core_reset says whether this recovery pulsed @hw's reset lines itself.
 */
static int
rk_mpp_hw_finish_recovery(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
			  struct rk_mpp_cluster_recovery_result *result,
			  bool core_reset)
{
	int isolate_ret;
	int ret;

	lockdep_assert_held(&hw->run_lock);
	if (result->reset_effect == RK_MPP_RESET_TERMINALLY_ISOLATED)
		return 0;
	if (WARN_ON_ONCE(result->reset_effect !=
			 RK_MPP_RESET_TRANSLATIONS_LOST ||
			 !result->quiesced))
		return -EIO;

	ret = rk_mpp_hw_refresh_iommu(hw, job, core_reset);
	if (!ret) {
		result->reusable = rk_mpp_hw_usable(hw);
		return 0;
	}

	result->refresh_error = ret;
	rk_mpp_hw_handle_reset_failure(hw, ret);
	isolate_ret = rk_mpp_hw_terminal_isolate(hw);
	result->isolation_error = isolate_ret;
	if (!isolate_ret)
		rk_mpp_recovery_result_terminal(result);

	return 0;
}

static int
rk_mpp_hw_stop_and_recover(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
			   struct rk_mpp_cluster_recovery_result *result)
{
	int ret;

	ret = rk_mpp_hw_stop_active(hw, result);
	if (ret)
		return ret;

	return rk_mpp_hw_finish_recovery(hw, job, result, true);
}

/*
 * Refresh for a provider fault whose job was retired before the fault worker
 * could claim it. No reset is issued here; the effect is recorded only so the
 * common refresh and failure handling apply.
 */
static int
rk_mpp_hw_recover_iommu_fault(struct rk_mpp_hw *hw,
			      struct rk_mpp_cluster_recovery_result *result)
{
	rk_mpp_recovery_result_init(result);
	result->reset_effect = RK_MPP_RESET_TRANSLATIONS_LOST;
	result->quiesced = true;

	return rk_mpp_hw_finish_recovery(hw, NULL, result, false);
}

static bool
rk_mpp_hw_active_job_is(struct rk_mpp_hw *hw, const struct rk_mpp_job *match)
{
	unsigned long flags;
	bool active;

	spin_lock_irqsave(&hw->lock, flags);
	active = rk_mpp_hw_active_activation_locked(hw) == match->current_activation;
	spin_unlock_irqrestore(&hw->lock, flags);

	return active;
}

static bool
rk_mpp_hw_job_is_quarantined(struct rk_mpp_hw *hw,
			     const struct rk_mpp_job *job)
{
	struct rk_mpp_activation *activation;
	unsigned long flags;
	bool quarantined;

	spin_lock_irqsave(&hw->lock, flags);
	activation = READ_ONCE(job->current_activation);
	quarantined = activation && activation->selected_hw == hw &&
		activation->slot_state == RK_MPP_ACTIVATION_QUARANTINED;
	spin_unlock_irqrestore(&hw->lock, flags);

	return quarantined;
}

static struct rk_mpp_hw *
rk_mpp_hw_get_active_ccu_if(struct rk_mpp_hw *hw,
			    const struct rk_mpp_activation *match,
			    u64 generation)
{
	struct rk_mpp_activation *activation;
	struct rk_mpp_hw *ccu = NULL;
	struct rk_mpp_job *job;
	unsigned long flags;

	spin_lock_irqsave(&hw->lock, flags);
	activation = rk_mpp_hw_active_activation_locked(hw);
	job = rk_mpp_activation_job(activation);
	if (job && (!match || activation == match) &&
	    (!generation ||
	     rk_mpp_hw_active_generation_locked(hw) == generation) &&
	    rk_mpp_job_resources(job)->rkvdec_ccu) {
		ccu = rk_mpp_job_resources(job)->rkvdec_ccu;
		rk_mpp_hw_get(ccu);
	}
	spin_unlock_irqrestore(&hw->lock, flags);

	return ccu;
}

static struct rk_mpp_hw *
rk_mpp_hw_get_active_ccu_for_job(struct rk_mpp_hw *hw,
				 struct rk_mpp_job *match)
{
	struct rk_mpp_activation *activation;
	struct rk_mpp_hw *ccu = NULL;
	unsigned long flags;

	spin_lock_irqsave(&hw->lock, flags);
	activation = rk_mpp_hw_active_activation_locked(hw);
	if (activation && activation->job == match && rk_mpp_job_resources(match)->rkvdec_ccu) {
		ccu = rk_mpp_job_resources(match)->rkvdec_ccu;
		rk_mpp_hw_get(ccu);
	}
	spin_unlock_irqrestore(&hw->lock, flags);

	return ccu;
}

/*
 * Return true only when this dispatch can no longer start or own hardware.
 * The caller has set job->canceled, so a job that is not active once
 * run_lock is held can never be installed afterwards.
 *
 * Completion has exactly one owner.  A job leaves the scheduler queue once,
 * under sched_lock, and whoever unqueued it completes it if it never reaches
 * hardware: the scheduler worker after a failed submit, a queue sweep, or
 * this abort when @queue_owner reports that rk_mpp_job_dequeue() removed it.
 * A job that reached hardware is completed by the holder of its active-slot
 * claim.  A job this abort neither unqueued nor claimed is therefore left to
 * that other owner: completing it here too would finalize it twice and drain
 * an activation the owner is still using.
 */
static bool
rk_mpp_hw_abort_job(struct rk_mpp_job *job,
		    enum rk_mpp_activation_transition_reason reason,
		    int result, bool queue_owner)
{
	struct rk_mpp_hw *hw = rk_mpp_job_get_hw(job);
	struct rk_mpp_cluster_recovery_result ccu_recovery = {
		.reusable = true,
	};
	struct rk_mpp_cluster_recovery_result recovery = {
		.reusable = true,
	};
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_hw *ccu;
	bool active_owned;
	struct mutex *dchs_lock = NULL;
	bool hard_ccu_abort = false;
	bool irq_disabled;
	bool dispatch_retired = false;
	int ccu_stop_ret = 0;
	int reset_ret = 0;

	/*
	 * Only a completer releases the selected core, so a job that was not
	 * unqueued here and has none is already in its owner's terminal tail.
	 */
	if (!hw)
		return queue_owner ? rk_mpp_job_complete(job, result) : true;

	/*
	 * A job this abort did not unqueue is with the scheduler worker or on
	 * hardware.  The caller has set job->canceled, so it cannot start
	 * anew, and its IRQ or watchdog completes it and wakes the session;
	 * arbitration still reports the cancellation over a clean completion.
	 * Wait here, before the drain below takes the watchdog and the IRQ
	 * away from the frame.  If the wait expires, the frame is overdue and
	 * the reset path below takes the core exactly as before.
	 */
	if (!queue_owner && rk_mpp_hw_abort_defers_to_frame(hw, reason))
		wait_event_timeout(job->session->wait,
				   READ_ONCE(job->state) == RK_MPP_JOB_DONE,
				   msecs_to_jiffies(RK_MPP_ABORT_FRAME_WAIT_MS));

	rk_mpp_hw_cancel_timeout_sync(hw);
	irq_disabled = rk_mpp_hw_disable_irq(hw);
	rk_mpp_hw_synchronize_hardirq(hw);
	ccu = rk_mpp_hw_get_active_ccu_for_job(hw, job);
	if (ccu)
		mutex_lock(&ccu->ccu_recovery_lock);
	mutex_lock(&hw->run_lock);
	active_owned = rk_mpp_hw_active_job_is(hw, job);
	if (!active_owned) {
		if (rk_mpp_hw_job_is_quarantined(hw, job))
			goto out_unlock_core;
		dispatch_retired = true;
		/*
		 * The synchronous drain above had to run before run_lock (the
		 * timeout worker takes run_lock), so it cleared the watchdog
		 * slot for whatever job owns this core.  If that job is not
		 * ours -- an unrelated session's job queued to or running on
		 * the same core -- restore its watchdog before leaving, or its
		 * software timeout is silently gone for the rest of its life.
		 * This is a no-op when the core has no active job.
		 */
		rk_mpp_hw_schedule_timeout(hw);
	}
	hard_ccu_abort = active_owned && ccu && rk_mpp_job_resources(job)->rkvdec_ccu_started &&
			 rk_mpp_job_resources(job)->rkvdec_ccu == ccu;
	/*
	 * Keep the active reference, power pins, and descriptor association
	 * intact unless the shared coordinator has positively stopped DMA.
	 * A quarantined-but-live descriptor is safer than freeing memory that
	 * hardware may still fetch.
	 */
	if (hard_ccu_abort) {
		ccu_stop_ret =
			rk_mpp_rkvdec2_force_stop_ccu(ccu, &ccu_recovery);
		if (ccu_stop_ret)
			goto out_unlock_core;
	}
	if (active_owned && rk_mpp_hw_clear_active_job(hw, job, reason, NULL,
						       &claim)) {
		dchs_lock = rk_mpp_rkvenc2_dchs_lifecycle_lock(job);
		reset_ret = rk_mpp_hw_stop_job(hw, job, &recovery);
		if (reset_ret) {
			rk_mpp_hw_restore_or_quarantine(hw,
							hard_ccu_abort ? ccu : NULL,
							&claim, false,
					reset_ret, reset_ret, &recovery,
					hard_ccu_abort ? ccu_stop_ret : 0,
					hard_ccu_abort ? &ccu_recovery : NULL);
			goto out_unlock_core;
		}
		if (hard_ccu_abort) {
			if (WARN_ON_ONCE(!rk_mpp_activation_finish_terminal(hw,
									    ccu, &claim,
									 reset_ret,
									 &recovery,
									 ccu_stop_ret,
									 &ccu_recovery))) {
				rk_mpp_hw_restore_or_quarantine(hw, ccu, &claim, false,
								-EUCLEAN, reset_ret,
								&recovery,
								ccu_stop_ret,
								&ccu_recovery);
				reset_ret = -EUCLEAN;
				goto out_unlock_core;
			}
		} else if (WARN_ON_ONCE(!rk_mpp_activation_finish_terminal(hw,
								      NULL, &claim,
								      reset_ret,
								      &recovery, 0,
								      NULL))) {
			rk_mpp_hw_restore_or_quarantine(hw, NULL, &claim, false,
							-EUCLEAN, reset_ret,
							&recovery, 0,
							NULL);
			reset_ret = -EUCLEAN;
			goto out_unlock_core;
		}
		dispatch_retired = true;
		rk_mpp_hw_power_off(hw);
		dispatch_retired =
			rk_mpp_activation_complete_claim(job, &claim, result);
		WARN_ON_ONCE(!dispatch_retired);
	}
out_unlock_core:
	rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
	rk_mpp_hw_enable_irq(hw, irq_disabled);
	mutex_unlock(&hw->run_lock);
	if (hard_ccu_abort && !ccu_stop_ret) {
		int restart_ret = -EIO;

		rk_mpp_rkvdec2_drain_ccu_done_jobs(ccu);
		if (!ccu_stop_ret && !reset_ret && ccu_recovery.reusable &&
		    recovery.reusable) {
			rk_mpp_cluster_prepare_resend_chain(READ_ONCE(ccu->cluster),
							    ccu);
			restart_ret =
				rk_mpp_rkvdec2_restart_ccu_unfinished_jobs(ccu, &ccu_recovery);
		}
		if (restart_ret < 0) {
			ccu_stop_ret = rk_mpp_rkvdec2_force_stop_ccu(ccu, &ccu_recovery);
			if (!ccu_stop_ret)
				rk_mpp_hw_abort_ccu_active_dependents(
					ccu, hw, -ECANCELED, &ccu_recovery);
		}
	}
	if (ccu)
		mutex_unlock(&ccu->ccu_recovery_lock);
	if (dispatch_retired && !active_owned && queue_owner)
		dispatch_retired = rk_mpp_job_complete(job, result);
	if (!dispatch_retired && READ_ONCE(job->state) == RK_MPP_JOB_DONE)
		dispatch_retired = true;
	rk_mpp_hw_put(ccu);
	rk_mpp_hw_put(hw);

	return dispatch_retired;
}

static void rk_mpp_hw_schedule_timeout(struct rk_mpp_hw *hw)
{
	struct rk_mpp_activation_ref replacement = {};
	struct rk_mpp_activation_ref old = {};
	struct rk_mpp_activation *activation;
	struct rk_mpp_job *job;
	unsigned long deadline;
	unsigned long flags;
	unsigned long now;

	spin_lock_irqsave(&hw->lock, flags);
	activation = rk_mpp_hw_active_activation_locked(hw);
	job = rk_mpp_activation_job(activation);
	if (hw->active_ref.activation != hw->timeout_ref.activation ||
	    hw->active_ref.generation != hw->timeout_ref.generation) {
		if (!rk_mpp_activation_ref_empty(&hw->active_ref) &&
		    WARN_ON_ONCE(!rk_mpp_activation_ref_clone(&replacement,
							      &hw->active_ref)))
			goto snapshot_deadline;
		if (!rk_mpp_activation_ref_empty(&hw->timeout_ref) &&
		    WARN_ON_ONCE(!rk_mpp_activation_ref_move(&old,
							     &hw->timeout_ref)))
			goto snapshot_deadline;
		if (!rk_mpp_activation_ref_empty(&replacement) &&
		    WARN_ON_ONCE(!rk_mpp_activation_ref_move(&hw->timeout_ref,
							     &replacement)))
			goto snapshot_deadline;
	}
	/*
	 * Only a newly installed generation starts a new window.
	 * rk_mpp_hw_abort_job()
	 * must drain the watchdog before it can take run_lock, so it clears
	 * the slot for whatever job owns the core and restores it here -- and
	 * an unrelated session can drive that path as fast as it likes via
	 * RESET_SESSION or close(). Handing out a fresh full window each time
	 * let it postpone another session's watchdog indefinitely, which on a
	 * wedged core is the only recovery there is.
	 */
	if (activation && !activation->watchdog_deadline_valid) {
		activation->watchdog_deadline = jiffies +
			msecs_to_jiffies(RK_MPP_WORK_TIMEOUT_MS);
		activation->watchdog_deadline_valid = true;
	}
snapshot_deadline:
	deadline = activation ? activation->watchdog_deadline : 0;
	spin_unlock_irqrestore(&hw->lock, flags);
	if (!rk_mpp_activation_ref_empty(&replacement))
		WARN_ON_ONCE(!rk_mpp_activation_ref_put(&replacement));
	if (!rk_mpp_activation_ref_empty(&old))
		WARN_ON_ONCE(!rk_mpp_activation_ref_put(&old));

	if (job) {
		/*
		 * time_after() is load-bearing, not defensive: deadline - now
		 * on an already-expired deadline underflows to a delay of
		 * roughly forever. Clamp it to the next tick instead.
		 */
		now = jiffies;
		mod_delayed_work(system_wq, &hw->timeout_work,
				 time_after(deadline, now) ? deadline - now : 1);
	}
}

static int rk_mpp_cluster_start_ccu_job(struct rk_mpp_job *job)
{
	const struct rk_mpp_rkvdec2_link_info *link_info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	struct rk_mpp_hw *ccu = rk_mpp_job_resources(job)->rkvdec_ccu;
	struct rk_mpp_cluster *cluster = ccu ? READ_ONCE(ccu->cluster) : NULL;
	void __iomem *ccu_regs;
	u32 ccu_en;
	u32 i;
	bool add_mode;
	bool ccu_powered_now = false;
	bool cores_powered_now = false;
	int ret;

	ret = rk_mpp_cluster_validate_job(cluster, job);
	if (ret)
		return ret;
	if (!rk_mpp_job_resources(job)->rkvdec_ccu_desc_valid ||
	    !rk_mpp_job_resources(job)->rkvdec_link_active)
		return -EOPNOTSUPP;
	if (!rk_mpp_rkvdec2_link_regs_ready(hw, link_info) ||
	    !rk_mpp_rkvdec2_ccu_regs_ready(ccu))
		return -EOPNOTSUPP;
	if (!rk_mpp_job_resources(job)->rkvdec_ccu_core_work)
		return -EINVAL;

	lockdep_assert_held(&ccu->ccu_recovery_lock);

	ret = rk_mpp_rkvdec2_acquire_ccu_power(job, ccu, &ccu_powered_now);
	if (ret)
		return ret;

	if (!rk_mpp_hw_usable(ccu) || !rk_mpp_hw_usable(hw) ||
	    READ_ONCE(job->canceled)) {
		ret = READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
		goto err_power_off;
	}

	ccu_regs = ccu->regs[0];
	mutex_lock(&ccu->run_lock);
	if (!rk_mpp_hw_usable(ccu) || !rk_mpp_hw_usable(hw) ||
	    READ_ONCE(job->canceled)) {
		ret = READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
		goto err_unlock_ccu;
	}
	ccu_en = readl_relaxed(ccu_regs + RK_MPP_RKVDEC_CCU_WORK_BASE);
	add_mode = ccu_en && rk_mpp_cluster_ccu_has_jobs(cluster, ccu);
	if (ccu_en && !add_mode) {
		ret = -EBUSY;
		goto err_unlock_ccu;
	}

	if (!add_mode) {
		if (!rk_mpp_cluster_power_lease_core_count(job)) {
			ret = rk_mpp_cluster_power_lease_acquire(job,
				rk_mpp_job_resources(job)->rkvdec_ccu_core_work);
			if (ret)
				goto err_unlock_ccu;
			cores_powered_now = true;
		}

		ret = rk_mpp_rkvdec2_configure_cache(hw);
		if (ret)
			goto err_unlock_ccu;
		rk_mpp_rkvdec2_prepare_core_for_ccu(hw);
		for (i = 0; i < rk_mpp_cluster_power_lease_core_count(job); i++) {
			struct rk_mpp_hw *core =
				rk_mpp_cluster_power_lease_core(job, i);

			if (core == hw)
				continue;
			ret = rk_mpp_rkvdec2_configure_cache(core);
			if (ret)
				goto err_unlock_ccu;
			rk_mpp_rkvdec2_prepare_core_for_ccu(core);
		}

		writel_relaxed(rk_mpp_job_resources(job)->rkvdec_ccu_core_work,
			       ccu_regs + RK_MPP_RKVDEC_CCU_CORE_WORK_BASE);
		writel_relaxed(rk_mpp_job_resources(job)->rkvdec_ccu_ctrl,
			       ccu_regs + RK_MPP_RKVDEC_CCU_CTRL_BASE);
		writel_relaxed(rk_mpp_job_resources(job)->rkvdec_ccu_cfg_addr,
			       ccu_regs + RK_MPP_RKVDEC_CCU_CFG_ADDR_BASE);
		writel_relaxed(rk_mpp_job_resources(job)->rkvdec_ccu_work,
			       ccu_regs + RK_MPP_RKVDEC_CCU_WORK_BASE);
	}
	writel_relaxed(rk_mpp_rkvdec2_ccu_link_mode(job, add_mode),
		       ccu_regs + RK_MPP_RKVDEC_CCU_LINK_MODE_BASE);

	/*
	 * Match rkvdec2_hard_ccu_enqueue(): invalidate the IOTLB before every
	 * CFG_DONE, in add mode too, so the descriptor the CCU is about to
	 * fetch and the task's buffers cannot be resolved through stale
	 * translations left over from a previous job's mappings.  Admission
	 * (rk_mpp_rkvdec2_hard_ccu_dma_ready_locked) has proved every sibling
	 * core shares this domain, so one flush covers whichever core the CCU
	 * dispatches the descriptor to.
	 */
	if (hw->iommu_domain && hw->iommu_domain->ops)
		iommu_flush_iotlb_all(hw->iommu_domain);
	if (!add_mode) {
		ret = rk_mpp_cluster_publish_register_leases(job);
		if (ret)
			goto err_unlock_ccu;
	}

	ret = rk_mpp_cluster_publish_ccu_job(cluster, job, ccu_regs);
	if (ret)
		goto err_unlock_ccu;
	rk_mpp_count_started_core(job);
	mutex_unlock(&ccu->run_lock);

	return 0;

err_unlock_ccu:
	mutex_unlock(&ccu->run_lock);
err_power_off:
	if (cores_powered_now)
		rk_mpp_cluster_power_lease_release(job);
	if (ccu_powered_now)
		rk_mpp_rkvdec2_release_ccu_power(job, ccu);
	return ret;
}

static int rk_mpp_rkvdec2_restart_ccu_job(struct rk_mpp_job *job)
{
	struct rk_mpp_hw *hw = rk_mpp_job_get_hw(job);
	int ret;

	if (!hw)
		return -EINVAL;
	if (!mutex_trylock(&hw->run_lock)) {
		ret = -EBUSY;
		goto out_put;
	}
	if (!READ_ONCE(rk_mpp_job_resources(job)->rkvdec_ccu_started) ||
	    !rk_mpp_job_resources(job)->rkvdec_ccu) {
		ret = -EINVAL;
		goto out_unlock;
	}
	if (!rk_mpp_hw_active_job_is(hw, job)) {
		ret = -ENOENT;
		goto out_unlock;
	}

	rk_mpp_hw_cancel_timeout(hw);
	ret = rk_mpp_cluster_start_ccu_job(job);

out_unlock:
	mutex_unlock(&hw->run_lock);
out_put:
	rk_mpp_hw_put(hw);
	return ret;
}

static int
rk_mpp_rkvdec2_prepare_ccu_retry_job(struct rk_mpp_job *job,
				     struct rk_mpp_activation *successor,
				     const struct rk_mpp_cluster_recovery_result *group)
{
	struct rk_mpp_hw *hw = rk_mpp_job_get_hw(job);
	struct rk_mpp_activation *old;
	struct rk_mpp_activation_retry_token token = {};
	struct rk_mpp_cluster_recovery_result recovery;
	bool irq_disabled;
	int ret = 0;

	if (!hw)
		return -EINVAL;
	/*
	 * recovery_lock is held by every caller. Do not synchronously wait for
	 * a threaded hard-CCU IRQ that can itself be waiting on that mutex.
	 */
	irq_disabled = rk_mpp_hw_disable_irq_nosync(hw);
	rk_mpp_hw_synchronize_hardirq(hw);
	if (!mutex_trylock(&hw->run_lock)) {
		rk_mpp_hw_enable_irq(hw, irq_disabled);
		ret = -EBUSY;
		goto out_put;
	}
	if (!READ_ONCE(rk_mpp_job_resources(job)->rkvdec_ccu_started) ||
	    !rk_mpp_job_resources(job)->rkvdec_ccu) {
		ret = -EINVAL;
		goto out_unlock;
	}
	mutex_lock(&job->session->lock);
	old = READ_ONCE(job->current_activation);
	mutex_unlock(&job->session->lock);
	if (!rk_mpp_hw_active_retry_ready(hw, job, old)) {
		ret = -ENOENT;
		goto out_unlock;
	}
	if (!rk_mpp_hw_commit_active_retry(hw, job, old, successor, group,
					   &token)) {
		ret = -EAGAIN;
		goto out_unlock;
	}

	rk_mpp_hw_cancel_timeout(hw);
	ret = rk_mpp_hw_stop_and_recover(hw, job, &recovery);
	if (!rk_mpp_activation_finish_retry(hw, &token, ret, &recovery)) {
		ret = ret ?: -EUCLEAN;
		goto out_unlock;
	}
	if (ret)
		goto out_unlock;
	if (!recovery.quiesced || !recovery.reusable) {
		ret = -EIO;
		goto out_unlock;
	}

out_unlock:
	rk_mpp_hw_enable_irq(hw, irq_disabled);
	mutex_unlock(&hw->run_lock);
out_put:
	rk_mpp_hw_put(hw);
	return ret;
}

static int
rk_mpp_rkvdec2_restart_ccu_unfinished_jobs(struct rk_mpp_hw *ccu,
					   const struct rk_mpp_cluster_recovery_result *group)
{
	struct rk_mpp_cluster *cluster = READ_ONCE(ccu->cluster);
	struct rk_mpp_activation **successors;
	struct rk_mpp_job **jobs;
	u32 count;
	u32 i;
	int ret;

	if (!group || !group->quiesced || !group->reusable)
		return -EINVAL;
	ret = rk_mpp_cluster_collect_unfinished_jobs(cluster, ccu,
						     &jobs, &count);
	if (ret || !count)
		return ret;
	successors = kcalloc(count, sizeof(*successors), GFP_KERNEL);
	if (!successors) {
		ret = -ENOMEM;
		goto out_put_jobs;
	}
	for (i = 0; i < count; i++) {
		successors[i] = rk_mpp_activation_alloc_successor(jobs[i]);
		if (!successors[i]) {
			ret = -ENOMEM;
			goto out_free_successors;
		}
	}

	for (i = 0; i < count; i++) {
		struct rk_mpp_activation *successor = successors[i];

		ret = rk_mpp_rkvdec2_prepare_ccu_retry_job(jobs[i], successor, group);
		if (!list_empty(&successor->job_link))
			successors[i] = NULL;
		if (ret)
			goto out_free_successors;
	}

	for (i = 0; i < count; i++) {
		ret = rk_mpp_rkvdec2_restart_ccu_job(jobs[i]);
		if (ret)
			break;
	}

out_free_successors:
	for (i = 0; i < count; i++)
		rk_mpp_activation_free_unpublished(successors[i]);
	kfree(successors);
out_put_jobs:
	for (i = 0; i < count; i++)
		rk_mpp_job_put(jobs[i]);
	kfree(jobs);

	return ret ?: (int)count;
}

/*
 * Ready status only proves the core finished consuming the task; its write
 * channel can still hold reconstruction data on the bus.  Poll the BUS_IDLE
 * flag before a completion is acted on, so completing a job also proves its
 * writeback drained -- the same proof the recovery path demands before it
 * reuses a core.  A timeout is counted and reported but does not fail the
 * job: the data race it indicates is already the caller's status quo.
 *
 * Callers hold the core's run_lock with the completing job still accounted
 * as in flight, so the register window is provably powered.
 */
static int rk_mpp_rkvdec2_wait_bus_idle(struct rk_mpp_hw *hw, bool *checked)
{
	u32 value;
	int ret;

	if (checked)
		*checked = false;
	if (atomic_read(&hw->power_count) <= 0 ||
	    !rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVDEC_DEBUG_INT_BASE,
				       sizeof(u32)))
		return -EOPNOTSUPP;
	if (checked)
		*checked = true;

	ret = readl_poll_timeout(hw->regs[0] + RK_MPP_RKVDEC_DEBUG_INT_BASE,
				 value, value & RK_MPP_RKVDEC_DEBUG_BUS_IDLE,
				 1, RK_MPP_CCU_STOP_TIMEOUT_US);
	if (ret) {
		atomic_inc(&hw->srv->rkvdec_bus_not_idle_count);
		if (hw->dev)
			dev_warn_ratelimited(hw->dev,
					     "completing job with bus not idle after %uus\n",
					     RK_MPP_CCU_STOP_TIMEOUT_US);
	}

	return ret;
}

static u32 rk_mpp_rkvdec2_drain_ccu_done_jobs(struct rk_mpp_hw *ccu)
{
	const struct rk_mpp_rkvdec2_link_info *link_info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_job *job;
	struct rk_mpp_cluster *cluster = READ_ONCE(ccu->cluster);
	u32 completed = 0;

	while ((job = rk_mpp_cluster_first_done_job(cluster, ccu))) {
		struct rk_mpp_hw *hw = rk_mpp_job_get_hw(job);
		struct rk_mpp_activation_claim_token claim = {};
		struct rk_mpp_cluster_recovery_result ccu_recovery;
		struct rk_mpp_cluster_recovery_result recovery;
		enum rk_mpp_activation_terminal_observation observation =
			RK_MPP_ACTIVATION_OBSERVATION_CCU_DONE_ACCEPTED;
		bool bus_idle_checked = false;
		bool ccu_error;
		bool finished;
		bool quarantined;
		void *link_vaddr;
		u32 completed_status;
		u32 irq_status = 0;
		int bus_idle_status;
		int reset_ret = 0;
		int stop_ret = 0;
		int ret;

		if (!hw || !READ_ONCE(rk_mpp_job_resources(job)->rkvdec_ccu_started)) {
			rk_mpp_hw_put(hw);
			rk_mpp_job_put(job);
			break;
		}
		mutex_lock(&hw->run_lock);

		if (!rk_mpp_hw_take_active_if(hw, job, &irq_status, &claim)) {
			mutex_unlock(&hw->run_lock);
			rk_mpp_hw_put(hw);
			rk_mpp_job_put(job);
			break;
		}

		rk_mpp_hw_cancel_timeout(hw);
		link_vaddr = rk_mpp_job_resources(job)->rkvdec_link_vaddr;
		completed_status = rk_mpp_rkvdec2_link_table_irq_status(link_info,
									link_vaddr, irq_status);
		ret = rk_mpp_rkvdec2_read_ccu_link_table(job, link_info,
							 irq_status);
		if (!ret &&
		    job->reg_result.regions[0].reg_words >
			RK_MPP_RKVDEC_LINK_STATUS_WORD)
			completed_status =
				job->reg_result.regions[0].regs[
					RK_MPP_RKVDEC_LINK_STATUS_WORD];
		rk_mpp_debug_record_job(job, RK_MPP_DEBUG_IRQ, ret,
					completed_status, 0);
		ccu_error = !!(completed_status & link_info->err_mask);
		if (ccu_error)
			stop_ret = rk_mpp_rkvdec2_force_stop_ccu(ccu, &ccu_recovery);
		if (stop_ret) {
			/*
			 * The descriptor may still be DMA-visible. Transfer the
			 * detached active reference back to the slot and retain
			 * every resource that makes that descriptor valid.
			 */
			rk_mpp_hw_restore_or_quarantine(hw, ccu, &claim, false,
							stop_ret, 0, NULL, stop_ret,
							&ccu_recovery);
			mutex_unlock(&hw->run_lock);
			rk_mpp_job_put(job);
			rk_mpp_hw_put(hw);
			break;
		}

		if (ccu_error)
			reset_ret =
				rk_mpp_hw_stop_and_recover(hw, job, &recovery);
		if (!ret)
			ret = stop_ret ?: reset_ret;
		if (ccu_error &&
		    WARN_ON_ONCE(!rk_mpp_activation_finish_terminal(hw, ccu,
								    &claim,
								       reset_ret,
								       &recovery,
								       stop_ret,
								       &ccu_recovery))) {
			rk_mpp_hw_restore_or_quarantine(hw, ccu, &claim, false,
							-EUCLEAN, reset_ret, &recovery,
							stop_ret, &ccu_recovery);
			mutex_unlock(&hw->run_lock);
			rk_mpp_job_put(job);
			rk_mpp_hw_put(hw);
			break;
		}
		/*
		 * The CCU can run a descriptor on a core other than its
		 * software owner. Preserve the owner's advisory BUS_IDLE result
		 * as observation data; it is not cross-core quiescence proof.
		 */
		bus_idle_status =
			rk_mpp_rkvdec2_wait_bus_idle(hw, &bus_idle_checked);
		finished = ccu_error ||
			rk_mpp_activation_finish_observed_terminal(hw, ccu, &claim,
								   observation, completed_status,
				bus_idle_checked, bus_idle_status);
		if (WARN_ON_ONCE(!finished)) {
			quarantined =
				rk_mpp_activation_claim_quarantine(hw, ccu, &claim,
								   -EUCLEAN,
					0, NULL, 0, NULL);
			WARN_ON_ONCE(!quarantined);
			mutex_unlock(&hw->run_lock);
			rk_mpp_job_put(job);
			rk_mpp_hw_put(hw);
			break;
		}
		rk_mpp_hw_power_off(hw);
		WARN_ON_ONCE(!rk_mpp_activation_complete_claim(job, &claim, ret));
		mutex_unlock(&hw->run_lock);
		rk_mpp_job_put(job);
		completed++;
		if (ccu_error)
			rk_mpp_hw_abort_ccu_active_dependents(ccu, hw, -EIO,
							      &ccu_recovery);
		rk_mpp_hw_put(hw);
		if (ccu_error)
			break;
	}

	return completed;
}

static void
rk_mpp_hw_recover_active(struct rk_mpp_hw *hw, bool iommu_fault,
			 const struct rk_mpp_activation_ref *timeout_ref)
{
	struct rk_mpp_job *timeout_job = timeout_ref ?
		rk_mpp_activation_job(timeout_ref->activation) : NULL;
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_job *job;
	struct rk_mpp_hw *ccu = NULL;
	struct rk_mpp_cluster_recovery_result ccu_recovery = {
		.reusable = true,
	};
	struct rk_mpp_cluster_recovery_result recovery;
	struct rk_mpp_cluster_recovery_result idle_recovery;
	bool irq_disabled;
	bool hard_ccu_recovery;
	struct mutex *dchs_lock = NULL;
	bool fault_consumed = true;
	bool ccu_done = false;
	bool ccu_error = false;
	int ccu_stop_ret = 0;
	int recovery_result;
	int refresh_ret = 0;
	int reset_ret;
	int result;

	/*
	 * Synchronize this core's threaded IRQ before taking recovery_lock:
	 * a hard-CCU IRQ thread takes that lock before it drains the active
	 * activation.
	 */
	irq_disabled = rk_mpp_hw_disable_irq(hw);
	rk_mpp_hw_synchronize_hardirq(hw);
	ccu = rk_mpp_hw_get_active_ccu_if(hw,
					  iommu_fault ? NULL : timeout_ref->activation,
					  iommu_fault ? 0 : timeout_ref->generation);
	if (ccu)
		mutex_lock(&ccu->ccu_recovery_lock);
	mutex_lock(&hw->run_lock);
	if (iommu_fault)
		job = rk_mpp_hw_take_iommu_fault_job(hw, &fault_consumed,
						     &claim);
	else if (timeout_job &&
		 rk_mpp_hw_take_active_if_generation(hw, timeout_ref, NULL,
						     &claim))
		job = timeout_job;
	else
		job = NULL;
	if (!job) {
		if (iommu_fault && !fault_consumed) {
			rk_mpp_hw_enable_irq(hw, irq_disabled);
			mutex_unlock(&hw->run_lock);
			if (ccu)
				mutex_unlock(&ccu->ccu_recovery_lock);
			rk_mpp_hw_put(ccu);
			return;
		}
		/*
		 * Completion or abort may have stopped the marked generation
		 * before this worker acquired run_lock.  VSI masks its fault
		 * source in the provider IRQ, so refresh even without a job
		 * before allowing another generation onto the core.  Nothing
		 * resets the core here, so the Rockchip provider only gets
		 * its IOTLB flushed: whoever retired the job has either reset
		 * the core and restored its MMU or never started it.
		 */
		if (iommu_fault) {
			refresh_ret =
				rk_mpp_hw_recover_iommu_fault(hw, &idle_recovery);
		}
		rk_mpp_hw_enable_irq(hw, irq_disabled);
		mutex_unlock(&hw->run_lock);
		if (ccu)
			mutex_unlock(&ccu->ccu_recovery_lock);
		rk_mpp_hw_put(ccu);
		if (iommu_fault && hw->iommu_domain &&
		    !refresh_ret && idle_recovery.reusable)
			schedule_work(&hw->srv->sched_work);
		return;
	}
	if (iommu_fault)
		rk_mpp_hw_cancel_timeout(hw);
	dchs_lock = rk_mpp_rkvenc2_dchs_lifecycle_lock(job);
	hard_ccu_recovery = ccu && rk_mpp_job_resources(job)->rkvdec_ccu_started &&
			    rk_mpp_job_resources(job)->rkvdec_ccu == ccu;
	if (hard_ccu_recovery) {
		ccu_stop_ret =
			rk_mpp_rkvdec2_force_stop_ccu(ccu, &ccu_recovery);
		if (ccu_stop_ret) {
			/*
			 * Preserve the active reference and all DMA-visible
			 * storage if neither register polling nor reset asserted
			 * that the shared engine is quiescent.
			 */
			rk_mpp_hw_restore_or_quarantine(hw, ccu, &claim,
							iommu_fault, ccu_stop_ret,
							0, NULL,
							ccu_stop_ret,
							&ccu_recovery);
			rk_mpp_hw_handle_reset_failure(ccu, ccu_stop_ret);
			rk_mpp_hw_enable_irq(hw, irq_disabled);
			mutex_unlock(&hw->run_lock);
			mutex_unlock(&ccu->ccu_recovery_lock);
			rk_mpp_hw_put(ccu);
			return;
		}
		ccu_done =
			rk_mpp_rkvdec2_ccu_job_done(job,
						    &rk_mpp_rkvdec2_vdpu381_link_info);
		if (ccu_done) {
			result =
				rk_mpp_rkvdec2_read_ccu_link_table(job,
					&rk_mpp_rkvdec2_vdpu381_link_info, 0);
			ccu_error = !result &&
				rk_mpp_rkvdec2_ccu_job_error(job,
					&rk_mpp_rkvdec2_vdpu381_link_info);
		}
	}
	if (!iommu_fault)
		rk_mpp_debug_record_job(job, RK_MPP_DEBUG_TIMEOUT, -ETIMEDOUT,
					0, ccu_done);

	if (iommu_fault) {
		result = -EIO;
		recovery_result = result;
		dev_err_ratelimited(hw->dev,
				    "client %u job %u failed on IOMMU fault\n",
				    job->client_type, job->id);
	} else if (ccu_done) {
		recovery_result = ccu_error ? -EIO : -ETIMEDOUT;
		if (result)
			dev_err_ratelimited(hw->dev,
					    "client %u job %u hard-CCU readback failed: %d\n",
					    job->client_type, job->id, result);
	} else {
		result = -ETIMEDOUT;
		recovery_result = result;
		atomic_inc(&job->session->srv->timeout_count);
		dev_err_ratelimited(hw->dev,
				    "client %u job %u timed out\n",
				    job->client_type, job->id);
	}

	reset_ret = rk_mpp_hw_stop_job(hw, job, &recovery);
	if (reset_ret && !hard_ccu_recovery) {
		rk_mpp_hw_restore_or_quarantine(hw, NULL, &claim, iommu_fault,
						reset_ret, reset_ret, &recovery,
						0, NULL);
		rk_mpp_hw_handle_reset_failure(hw, reset_ret);
		rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
		rk_mpp_hw_enable_irq(hw, irq_disabled);
		mutex_unlock(&hw->run_lock);
		if (ccu)
			mutex_unlock(&ccu->ccu_recovery_lock);
		rk_mpp_hw_put(ccu);
		return;
	}
	if (!result)
		result = ccu_stop_ret ?: reset_ret;
	if (iommu_fault && recovery.refresh_error)
		dev_err_ratelimited(hw->dev,
				    "IOMMU refresh failed after fault: %d\n",
				    recovery.refresh_error);
	if (hard_ccu_recovery) {
		if (WARN_ON_ONCE(!rk_mpp_activation_finish_terminal(hw, ccu,
								    &claim,
								       reset_ret,
								       &recovery,
								       ccu_stop_ret,
								       &ccu_recovery))) {
			rk_mpp_hw_restore_or_quarantine(hw, ccu, &claim,
							iommu_fault, -EUCLEAN,
							reset_ret, &recovery,
							ccu_stop_ret,
							&ccu_recovery);
			rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
			rk_mpp_hw_enable_irq(hw, irq_disabled);
			mutex_unlock(&hw->run_lock);
			mutex_unlock(&ccu->ccu_recovery_lock);
			rk_mpp_hw_put(ccu);
			return;
		}
	} else if (WARN_ON_ONCE(!rk_mpp_activation_finish_terminal(hw, NULL,
			   &claim, reset_ret, &recovery, 0, NULL))) {
		rk_mpp_hw_restore_or_quarantine(hw, NULL, &claim, iommu_fault,
						-EUCLEAN, reset_ret, &recovery,
						0, NULL);
		rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
		rk_mpp_hw_enable_irq(hw, irq_disabled);
		mutex_unlock(&hw->run_lock);
		if (ccu)
			mutex_unlock(&ccu->ccu_recovery_lock);
		rk_mpp_hw_put(ccu);
		return;
	}
	rk_mpp_hw_power_off(hw);
	WARN_ON_ONCE(!rk_mpp_activation_complete_claim(job, &claim, result));
	rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
	rk_mpp_hw_enable_irq(hw, irq_disabled);
	mutex_unlock(&hw->run_lock);
	if (hard_ccu_recovery) {
		int restart_ret = -EIO;

		rk_mpp_rkvdec2_drain_ccu_done_jobs(ccu);
		if (!iommu_fault && !ccu_stop_ret && !reset_ret &&
		    ccu_recovery.reusable && recovery.reusable) {
			rk_mpp_cluster_prepare_resend_chain(READ_ONCE(ccu->cluster),
							    ccu);
			restart_ret =
				rk_mpp_rkvdec2_restart_ccu_unfinished_jobs(ccu, &ccu_recovery);
		}
		if (restart_ret < 0) {
			ccu_stop_ret = rk_mpp_rkvdec2_force_stop_ccu(ccu, &ccu_recovery);
			if (!ccu_stop_ret)
				rk_mpp_hw_abort_ccu_active_dependents(
					ccu, hw, recovery_result, &ccu_recovery);
		}
	}
	if (ccu)
		mutex_unlock(&ccu->ccu_recovery_lock);
	rk_mpp_hw_put(ccu);
}

static void rk_mpp_hw_timeout_work(struct work_struct *work)
{
	struct rk_mpp_hw *hw =
		container_of(to_delayed_work(work), struct rk_mpp_hw,
			     timeout_work);
	struct rk_mpp_activation_ref ref = {};
	bool early;

	if (!rk_mpp_hw_take_timeout_ref(hw, &ref))
		return;
	/*
	 * The job this worker was queued for can finish, and the next one start,
	 * before the line above runs.  Give a watchdog that is not due back.
	 */
	early = ref.activation->watchdog_deadline_valid &&
		time_before(jiffies, ref.activation->watchdog_deadline);
	if (!early)
		rk_mpp_hw_recover_active(hw, false, &ref);
	WARN_ON_ONCE(!rk_mpp_activation_ref_put(&ref));
	if (early)
		rk_mpp_hw_schedule_timeout(hw);
}

static void rk_mpp_hw_iommu_fault_work(struct work_struct *work)
{
	struct rk_mpp_hw *hw =
		container_of(work, struct rk_mpp_hw, iommu_fault_work);

	rk_mpp_hw_recover_active(hw, true, NULL);
}

static int
rk_mpp_hw_abort_active(struct rk_mpp_hw *hw, int result,
		       enum rk_mpp_activation_transition_reason reason)
{
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_job *job;
	struct rk_mpp_cluster_recovery_result recovery;
	struct mutex *dchs_lock = NULL;
	bool irq_disabled;
	int stop_ret;

	rk_mpp_hw_cancel_timeout_sync(hw);
	irq_disabled = rk_mpp_hw_disable_irq(hw);
	rk_mpp_hw_synchronize_hardirq(hw);

	mutex_lock(&hw->run_lock);
	job = rk_mpp_hw_take_active_job(hw, reason, NULL, &claim);
	if (!job) {
		rk_mpp_hw_enable_irq(hw, irq_disabled);
		mutex_unlock(&hw->run_lock);
		return 0;
	}

	dchs_lock = rk_mpp_rkvenc2_dchs_lifecycle_lock(job);
	stop_ret = rk_mpp_hw_stop_job(hw, job, &recovery);
	if (stop_ret) {
		rk_mpp_hw_restore_or_quarantine(hw, NULL, &claim, false, stop_ret,
						stop_ret, &recovery, 0, NULL);
		rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
		rk_mpp_hw_enable_irq(hw, irq_disabled);
		mutex_unlock(&hw->run_lock);
		return stop_ret;
	}
	if (WARN_ON_ONCE(!rk_mpp_activation_finish_terminal(hw, NULL, &claim,
							    stop_ret, &recovery,
							      0, NULL))) {
		rk_mpp_hw_restore_or_quarantine(hw, NULL, &claim, false, -EUCLEAN,
						stop_ret, &recovery, 0, NULL);
		rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
		rk_mpp_hw_enable_irq(hw, irq_disabled);
		mutex_unlock(&hw->run_lock);
		return -EUCLEAN;
	}
	rk_mpp_hw_power_off(hw);
	WARN_ON_ONCE(!rk_mpp_activation_complete_claim(job, &claim, result));
	rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
	rk_mpp_hw_enable_irq(hw, irq_disabled);
	mutex_unlock(&hw->run_lock);
	return 0;
}

/*
 * Abort an active HARD-CCU job while its coordinator's recovery lock is held.
 * Timeout work may already be blocked on that lock, so detach its target
 * without waiting synchronously; after recovery unlocks, the work rechecks an
 * empty active slot and drops its own reference.
 */
static int
rk_mpp_hw_abort_active_recovery_locked(struct rk_mpp_hw *hw,
				       struct rk_mpp_hw *ccu,
				       int result,
				       enum rk_mpp_activation_transition_reason reason,
				       const struct rk_mpp_cluster_recovery_result *group)
{
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_job *job;
	struct rk_mpp_cluster_recovery_result recovery;
	struct mutex *dchs_lock = NULL;
	bool irq_disabled;
	int stop_ret = 0;

	/*
	 * Callers hold the shared coordinator's recovery lock, but SOFT-CCU
	 * removal has no coordinator-level DMA stop proof. Each dependent must
	 * therefore stop or isolate independently before its job is released.
	 */
	rk_mpp_hw_cancel_timeout(hw);
	/*
	 * The coordinator recovery lock is held. A synchronous disable could
	 * wait forever for a hard-CCU thread blocked on the same mutex.
	 */
	irq_disabled = rk_mpp_hw_disable_irq_nosync(hw);
	rk_mpp_hw_synchronize_hardirq(hw);
	mutex_lock(&hw->run_lock);
	job = rk_mpp_hw_take_active_job(hw, reason, NULL, &claim);
	if (job) {
		/*
		 * Reset, power-off and completion are exactly the three
		 * operations the DCHS lifecycle lock serializes against a
		 * consumer's patch-through-START window on the sibling core.
		 * Unbinding the coordinator runs this path for both cores.
		 */
		dchs_lock = rk_mpp_rkvenc2_dchs_lifecycle_lock(job);
		stop_ret = rk_mpp_hw_stop_job(hw, job, &recovery);
		if (stop_ret) {
			rk_mpp_hw_restore_or_quarantine(hw, group ? ccu : NULL,
							&claim, false, stop_ret,
							stop_ret, &recovery, 0,
							group);
			job = NULL;
			goto out_unlock;
		}
		if (WARN_ON_ONCE(!rk_mpp_activation_finish_terminal(hw,
								    group ? ccu : NULL,
							 &claim, stop_ret,
							 &recovery, 0, group))) {
			rk_mpp_hw_restore_or_quarantine(hw, group ? ccu : NULL,
							&claim, false, -EUCLEAN,
							stop_ret, &recovery, 0,
							group);
			job = NULL;
			stop_ret = -EUCLEAN;
			goto out_unlock;
		}
		rk_mpp_hw_power_off(hw);
		WARN_ON_ONCE(!rk_mpp_activation_complete_claim(job, &claim, result));
	}
out_unlock:
	rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
	rk_mpp_hw_enable_irq(hw, irq_disabled);
	mutex_unlock(&hw->run_lock);
	return stop_ret;
}

static u32 rk_mpp_rkvdec2_stop_command(u32 core_work)
{
	u32 low = core_work & RK_MPP_RKVDEC_CCU_CORE_LOW_MASK;

	return low | (low << 16);
}

static bool
rk_mpp_rkvdec2_add_stop_core(struct rk_mpp_rkvdec2_stop_core *cores,
			     u32 *count, struct rk_mpp_hw *hw)
{
	u32 i;

	if (!hw)
		return true;
	for (i = 0; i < *count; i++) {
		if (cores[i].hw == hw)
			return true;
	}
	if (WARN_ON_ONCE(*count >= RK_MPP_RKVDEC_MAX_CCU_CORES))
		return false;

	rk_mpp_hw_get(hw);
	cores[*count].hw = hw;
	(*count)++;
	return true;
}

static bool
rk_mpp_cluster_collect_stop_cores(struct rk_mpp_cluster *cluster,
				  struct rk_mpp_hw *ccu,
				  struct rk_mpp_rkvdec2_stop_core *cores,
				  u32 *count, u32 *core_work)
{
	struct rk_mpp_job *job;
	unsigned long flags;
	bool complete = true;
	u32 i;

	*count = 0;
	*core_work = 0;
	if (WARN_ON_ONCE(rk_mpp_cluster_validate_ccu(cluster, ccu)))
		return false;
	spin_lock_irqsave(&ccu->lock, flags);
	list_for_each_entry(job, &ccu->rkvdec_ccu_jobs, rkvdec_ccu_node) {
		*core_work |= rk_mpp_job_resources(job)->rkvdec_ccu_core_work;
		complete &= rk_mpp_rkvdec2_add_stop_core(cores, count,
							 job->current_activation->selected_hw);
		for (i = 0; i < rk_mpp_cluster_power_lease_core_count(job); i++)
			complete &= rk_mpp_rkvdec2_add_stop_core(
				cores, count,
				rk_mpp_cluster_power_lease_core(job, i));
	}
	spin_unlock_irqrestore(&ccu->lock, flags);

	return complete;
}

static int rk_mpp_rkvdec2_poll_reset_bus_idle(struct rk_mpp_hw *hw)
{
	void __iomem *debug;
	u32 value;

	if (atomic_read(&hw->power_count) <= 0 ||
	    !rk_mpp_hw_reg_range_valid(hw, 0,
				       RK_MPP_RKVDEC_DEBUG_INT_BASE,
				       sizeof(u32)))
		return -ENODEV;

	debug = hw->regs[0] + RK_MPP_RKVDEC_DEBUG_INT_BASE;
	return readl_poll_timeout(debug, value,
				  value & RK_MPP_RKVDEC_DEBUG_BUS_IDLE, 1,
				  RK_MPP_CCU_STOP_TIMEOUT_US);
}

static int
rk_mpp_cluster_reset_valid_locked(struct rk_mpp_reset_domain *domain,
				  const struct rk_mpp_cluster_reset_request *request)
{
	struct rk_mpp_cluster *cluster;
	u32 i;

	lockdep_assert_held(&domain->lock);
	if (!request || !request->ccu || !request->cluster ||
	    !request->cores ||
	    request->count > RK_MPP_RKVDEC_MAX_CCU_CORES)
		return -EINVAL;

	lockdep_assert_held(&request->ccu->ccu_recovery_lock);
	lockdep_assert_held(&request->ccu->run_lock);
	cluster = READ_ONCE(request->ccu->cluster);
	if (cluster != request->cluster ||
	    READ_ONCE(cluster->coordinator) != request->ccu ||
	    READ_ONCE(cluster->reset_domain) != domain ||
	    READ_ONCE(request->ccu->reset_domain) != domain ||
	    list_empty(&request->ccu->reset_domain_link))
		return -EXDEV;

	for (i = 0; i < request->count; i++) {
		struct rk_mpp_hw *hw = request->cores[i].hw;

		if (!hw || READ_ONCE(hw->cluster) != cluster ||
		    READ_ONCE(hw->reset_domain) != domain ||
		    list_empty(&hw->reset_domain_link))
			return -EXDEV;
	}

	return 0;
}

/*
 * Own one physical HARD-CCU reset pulse. The caller keeps the existing
 * reference-pinned participant subset and order; the cluster only validates
 * those participants and the common reset authority. The domain mutex spans
 * reset writes and the single 10us delay. Register leases are revoked under
 * their raw spinlocks before the first reset write; logging, failure
 * publication, IOMMU isolation, and every other lock remain outside this
 * innermost sleepable leaf.
 */
static int
rk_mpp_cluster_reset_group(struct rk_mpp_cluster_reset_request *request,
			   struct rk_mpp_cluster_reset_result *result)
{
	struct rk_mpp_reset_domain *domain;
	struct rk_mpp_hw *ccu = request->ccu;
	bool ccu_pulse_active = false;
	int transaction_error = 0;
	u32 i;
	int ret;

	memset(result, 0, sizeof(*result));
	result->ccu_assert_ret = -ENODEV;
	ret = rk_mpp_reset_domain_begin(ccu, RK_MPP_RESET_DOMAIN_RESETTING,
					request);
	if (ret)
		return ret;

	domain = READ_ONCE(ccu->reset_domain);
	result->epoch = domain->reset_domain_epoch;
	for (i = 0; i < request->count; i++) {
		struct rk_mpp_hw *hw = request->cores[i].hw;

		rk_mpp_hw_invalidate_register_lease(hw, result->epoch);
	}
	rk_mpp_hw_invalidate_register_lease(ccu, result->epoch);
	for (i = 0; i < request->count; i++) {
		struct rk_mpp_rkvdec2_stop_core *core = &request->cores[i];
		struct rk_mpp_hw *hw = core->hw;

		core->reset_assert_ret = -ENODEV;
		core->reset_attempted = !READ_ONCE(hw->terminally_stopped);
		if (!core->reset_attempted)
			continue;
		if (hw->resets) {
			atomic_inc(&hw->srv->reset_count);
			atomic_inc(&hw->reset_pulse_active);
			core->reset_pulse_active = true;
			core->reset_assert_ret = rk_mpp_reset_domain_assert(hw);
			core->reset_asserted = !core->reset_assert_ret;
		}
		if (core->reset_assert_ret && !transaction_error)
			transaction_error = core->reset_assert_ret;
	}

	if (ccu->resets) {
		atomic_inc(&ccu->srv->reset_count);
		atomic_inc(&ccu->reset_pulse_active);
		ccu_pulse_active = true;
		result->ccu_assert_ret = rk_mpp_reset_domain_assert(ccu);
		result->ccu_reset_asserted = !result->ccu_assert_ret;
	}
	if (result->ccu_assert_ret && !transaction_error)
		transaction_error = result->ccu_assert_ret;

	fsleep(10);
	for (i = 0; i < request->count; i++) {
		struct rk_mpp_rkvdec2_stop_core *core = &request->cores[i];
		struct rk_mpp_hw *hw = core->hw;

		if (!core->reset_asserted ||
		    READ_ONCE(hw->terminally_stopped))
			continue;
		core->reset_deassert_ret = rk_mpp_reset_domain_deassert(hw);
		if (core->reset_deassert_ret && !transaction_error)
			transaction_error = core->reset_deassert_ret;
	}
	if (result->ccu_reset_asserted &&
	    !READ_ONCE(ccu->terminally_stopped)) {
		result->ccu_deassert_ret = rk_mpp_reset_domain_deassert(ccu);
		if (result->ccu_deassert_ret && !transaction_error)
			transaction_error = result->ccu_deassert_ret;
	}

	for (i = 0; i < request->count; i++) {
		struct rk_mpp_rkvdec2_stop_core *core = &request->cores[i];

		if (core->reset_pulse_active) {
			atomic_dec(&core->hw->reset_pulse_active);
			core->reset_pulse_active = false;
		}
	}
	if (ccu_pulse_active)
		atomic_dec(&ccu->reset_pulse_active);
	rk_mpp_reset_domain_finish(ccu, transaction_error);

	return 0;
}

/*
 * Stop one HARD-CCU chain and complete the reset's DMA disposition before
 * returning. The caller-pinned participants define the affected set; a zero
 * return proves cleanup-safe quiescence, while only result->reusable permits
 * descriptor resend or later admission through this recovery transaction.
 */
static int
rk_mpp_rkvdec2_force_stop_ccu(struct rk_mpp_hw *ccu,
			      struct rk_mpp_cluster_recovery_result *result)
{
	struct rk_mpp_rkvdec2_stop_core cores[RK_MPP_RKVDEC_MAX_CCU_CORES] = {};
	struct rk_mpp_cluster_dma_set dma_set;
	struct rk_mpp_cluster_reset_request reset_request;
	struct rk_mpp_cluster_reset_result reset_result;
	struct rk_mpp_cluster *cluster;
	struct rk_mpp_hw *refresh_failed_hw = NULL;
	void __iomem *regs;
	u32 core_command;
	u32 covered = 0;
	u32 core_work;
	u32 uncovered_work;
	u32 count;
	u32 value;
	u32 i;
	bool ccu_reset_asserted = false;
	bool collection_complete;
	bool coverage_failed;
	bool register_quiesced = false;
	bool reset_failed = false;
	bool reset_quiesced = false;
	bool terminal = false;
	int ccu_assert_ret = -ENODEV;
	int ccu_deassert_ret = 0;
	int dma_collect_ret = 0;
	int group_reset_ret;
	int refresh_ret = 0;
	int status_ret = -ENODEV;
	int terminal_ret = 0;
	int work_ret = -ENODEV;
	int error = -EIO;

	if (WARN_ON_ONCE(!result))
		return -EINVAL;
	rk_mpp_recovery_result_init(result);
	if (!ccu) {
		result->quiesced = true;
		result->reusable = true;
		return 0;
	}
	lockdep_assert_held(&ccu->ccu_recovery_lock);

	cluster = READ_ONCE(ccu->cluster);
	if (rk_mpp_cluster_validate_ccu(cluster, ccu)) {
		result->reset_error = -EXDEV;
		return -EXDEV;
	}
	if (!rk_mpp_cluster_ccu_has_jobs(cluster, ccu)) {
		result->quiesced = true;
		result->reusable = rk_mpp_hw_usable(ccu);
		return 0;
	}

	collection_complete =
		rk_mpp_cluster_collect_stop_cores(cluster, ccu, cores, &count,
						  &core_work);
	if (!collection_complete)
		terminal = true;
	for (i = 0; i < count; i++) {
		covered |= cores[i].hw->core_mask &
			   RK_MPP_RKVDEC_CCU_CORE_LOW_MASK;
	}
	uncovered_work = (core_work & RK_MPP_RKVDEC_CCU_CORE_LOW_MASK) &
			 ~covered;
	if (uncovered_work)
		terminal = true;
	coverage_failed = !collection_complete || uncovered_work;
	reset_request.cluster = cluster;
	reset_request.ccu = ccu;
	reset_request.cores = cores;
	reset_request.count = count;

	/*
	 * Once a previous terminal attempt drained coordinator power, MMIO is
	 * no longer safe. Recheck every descriptor-bearing core group and the
	 * coordinator power proof without touching registers. CCU-local state
	 * alone is never an aggregate proof for the shared chain.
	 */
	if (READ_ONCE(ccu->terminal_power_drained) ||
	    READ_ONCE(ccu->terminally_stopped)) {
		int ret;

		mutex_lock(&ccu->run_lock);
		dma_collect_ret =
			rk_mpp_cluster_collect_dma(&reset_request, &dma_set);
		mutex_unlock(&ccu->run_lock);
		result->dma_group_count = dma_set.count;
		result->refresh_error = dma_collect_ret;
		if (!collection_complete || uncovered_work)
			terminal_ret = -ENODEV;
		for (i = 0; i < count; i++) {
			ret = rk_mpp_hw_terminal_isolate(cores[i].hw);
			if (ret && !terminal_ret)
				terminal_ret = ret;
		}
		ret = rk_mpp_hw_terminal_isolate(ccu);
		if (ret && !terminal_ret)
			terminal_ret = ret;
		result->dma_group_isolation_count =
			rk_mpp_cluster_isolated_dma_count(&dma_set);
		if (!terminal_ret && result->dma_group_isolation_count !=
					     result->dma_group_count)
			terminal_ret = -EIO;
		result->isolation_error = terminal_ret;
		if (!terminal_ret)
			rk_mpp_recovery_result_terminal(result);
		for (i = 0; i < count; i++)
			rk_mpp_hw_put(cores[i].hw);

		return terminal_ret;
	}

	for (i = 0; i < count; i++) {
		cores[i].irq_disabled =
			rk_mpp_hw_disable_irq_nosync(cores[i].hw);
		rk_mpp_hw_synchronize_hardirq(cores[i].hw);
	}

	/*
	 * Core masks are hiword-update pairs. CORE_IDLE needs both the low
	 * values and their high write enables, while CORE_STA reports the low
	 * status bits. Include every pinned core even if a damaged descriptor
	 */
	core_command = rk_mpp_rkvdec2_stop_command(core_work | covered);

	mutex_lock(&ccu->run_lock);
	if (rk_mpp_rkvdec2_ccu_regs_ready(ccu) && core_command) {
		regs = ccu->regs[0];
		writel(core_command,
		       regs + RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE);
		writel(0, regs + RK_MPP_RKVDEC_CCU_WORK_BASE);
		work_ret = readl_poll_timeout(
			regs + RK_MPP_RKVDEC_CCU_WORK_BASE, value,
			!(value & RK_MPP_RKVDEC_CCU_WORK_EN), 1,
			RK_MPP_CCU_STOP_TIMEOUT_US);
		status_ret = readl_poll_timeout(
			regs + RK_MPP_RKVDEC_CCU_CORE_STA_BASE, value,
			!(value & (core_command &
				   RK_MPP_RKVDEC_CCU_CORE_LOW_MASK)),
			1, RK_MPP_CCU_STOP_TIMEOUT_US);
		register_quiesced = !work_ret && !status_ret;
	}

	/*
	 * The coordinator reset does not reset decoder cores. Assert every
	 * involved core reset independently; BUS_IDLE is an additional proof,
	 * not a substitute for resetting a core that should be reusable. Poll
	 * every participant before beginning the indivisible physical pulse.
	 */
	for (i = 0; i < count; i++) {
		struct rk_mpp_hw *hw = cores[i].hw;

		if (READ_ONCE(hw->terminally_stopped))
			continue;
		cores[i].bus_ret = rk_mpp_rkvdec2_poll_reset_bus_idle(hw);
	}

	dma_collect_ret =
		rk_mpp_cluster_collect_dma(&reset_request, &dma_set);
	result->dma_group_count = dma_set.count;
	if (dma_collect_ret) {
		result->refresh_error = dma_collect_ret;
		error = dma_collect_ret;
		terminal = true;
	}
	group_reset_ret =
		rk_mpp_cluster_reset_group(&reset_request, &reset_result);
	if (group_reset_ret) {
		ccu_assert_ret = group_reset_ret;
		result->reset_error = group_reset_ret;
		error = group_reset_ret;
		reset_failed = true;
		for (i = 0; i < count; i++) {
			struct rk_mpp_hw *hw = cores[i].hw;

			if (!READ_ONCE(hw->terminally_stopped))
				rk_mpp_hw_handle_reset_failure(hw, group_reset_ret);
		}
		rk_mpp_hw_handle_reset_failure(ccu, group_reset_ret);
		terminal = true;
	} else {
		ccu_assert_ret = reset_result.ccu_assert_ret;
		ccu_deassert_ret = reset_result.ccu_deassert_ret;
		ccu_reset_asserted = reset_result.ccu_reset_asserted;
		result->reset_effect = RK_MPP_RESET_TRANSLATIONS_LOST;
		result->reset_epoch = reset_result.epoch;
	}

	for (i = 0; !group_reset_ret && i < count; i++) {
		struct rk_mpp_hw *hw = cores[i].hw;
		int reset_ret = cores[i].reset_assert_ret;

		if (cores[i].reset_attempted && reset_ret) {
			/*
			 * BUS_IDLE can prove current quiescence, but without a
			 * successful reset future reuse is unsafe. Poison the
			 * core; the group-wide isolation below is the terminal
			 * DMA proof.
			 */
			error = reset_ret != -ENODEV ? reset_ret :
				cores[i].bus_ret ?: -EOPNOTSUPP;
			if (!result->reset_error)
				result->reset_error = error;
			rk_mpp_hw_handle_reset_failure(hw, error);
			terminal = true;
			reset_failed = true;
		}
	}

	if (!group_reset_ret && ccu_assert_ret) {
		error = ccu_assert_ret != -ENODEV ? ccu_assert_ret :
			work_ret ?: status_ret ?: -EOPNOTSUPP;
		if (!result->reset_error)
			result->reset_error = error;
		rk_mpp_hw_handle_reset_failure(ccu, error);
		terminal = true;
		reset_failed = true;
	}

	for (i = 0; !group_reset_ret && i < count; i++) {
		struct rk_mpp_hw *hw = cores[i].hw;
		int ret = cores[i].reset_deassert_ret;

		if (ret) {
			error = ret;
			if (!result->reset_error)
				result->reset_error = ret;
			rk_mpp_hw_handle_reset_failure(hw, ret);
			terminal = true;
			reset_failed = true;
		}
	}
	if (!group_reset_ret && ccu_deassert_ret) {
		error = ccu_deassert_ret;
		if (!result->reset_error)
			result->reset_error = ccu_deassert_ret;
		rk_mpp_hw_handle_reset_failure(ccu, ccu_deassert_ret);
		terminal = true;
		reset_failed = true;
	}
	if (reset_failed && !result->reset_error)
		result->reset_error = error;
	reset_quiesced = !coverage_failed && !reset_failed;
	result->quiesced = reset_quiesced;

	if (!terminal) {
		refresh_ret =
			rk_mpp_cluster_refresh_dma(&reset_request, &dma_set,
						   result, &refresh_failed_hw);
		if (refresh_ret) {
			result->refresh_error = refresh_ret;
			error = refresh_ret;
			if (refresh_failed_hw)
				rk_mpp_hw_handle_reset_failure(refresh_failed_hw,
							       refresh_ret);
			terminal = true;
		}
	}

	if (terminal) {
		int ret;

		/*
		 * An empty domain is attached per complete decoder IOMMU group,
		 * permanently blocking every known DMA client before descriptors
		 * can be released. Drain core power references first so the CCU's
		 * shared genpd can turn off when it has no IOMMU of its own.
		 */
		if (!READ_ONCE(ccu->recovery_failed))
			rk_mpp_hw_handle_reset_failure(ccu, error);
		for (i = 0; i < count; i++) {
			ret = rk_mpp_hw_terminal_isolate(cores[i].hw);
			if (ret && !terminal_ret)
				terminal_ret = ret;
		}
		ret = rk_mpp_hw_terminal_isolate(ccu);
		if (ret && !terminal_ret)
			terminal_ret = ret;
		result->dma_group_isolation_count =
			rk_mpp_cluster_isolated_dma_count(&dma_set);
		if (uncovered_work && !register_quiesced && !terminal_ret)
			terminal_ret = -ENODEV;
		if (!terminal_ret && result->dma_group_isolation_count !=
					     result->dma_group_count)
			terminal_ret = -EIO;
		result->isolation_error = terminal_ret;
		if (!terminal_ret)
			rk_mpp_recovery_result_terminal(result);
		dev_err_ratelimited(
			ccu->dev,
			"CCU recovery used terminal isolation (work %d status %d assert %d deassert %d isolate %d)\n",
			work_ret, status_ret, ccu_assert_ret, ccu_deassert_ret,
			terminal_ret);
	}
	if (!terminal)
		result->reusable = result->quiesced &&
			result->dma_group_refresh_count ==
				result->dma_group_count &&
			rk_mpp_cluster_reset_usable(&reset_request);
	mutex_unlock(&ccu->run_lock);

	for (i = 0; i < count; i++) {
		rk_mpp_hw_enable_irq(cores[i].hw, cores[i].irq_disabled);
		rk_mpp_hw_put(cores[i].hw);
	}

	WARN_ON_ONCE(!result->quiesced && !terminal && !register_quiesced &&
		     !ccu_reset_asserted && !count);
	if (terminal_ret && reset_quiesced)
		return 0;

	return terminal_ret;
}

static u32
rk_mpp_hw_collect_ccu_dependents(struct rk_mpp_hw *ccu,
				 struct rk_mpp_hw **deps, u32 capacity)
{
	struct rk_mpp_service *srv = ccu->srv;
	struct rk_mpp_hw *hw;
	u32 count = 0;

	if (WARN_ON_ONCE(!srv))
		return 0;

	/*
	 * Core identity allocation limits each hardware type to this fixed
	 * capacity, while CCU compatibility validation prevents unlike types
	 * from sharing a CCU node.  Snapshot references into the caller's
	 * bounded stack array so recovery remains available under memory
	 * pressure.  Abort/completion work must run after dropping hw_lock.
	 */
	mutex_lock(&srv->hw_lock);
	list_for_each_entry(hw, &srv->hw_list, link) {
		if (!hw->online || hw->ccu_node != ccu->dev->of_node)
			continue;
		if (WARN_ON_ONCE(count >= capacity))
			break;

		rk_mpp_hw_get(hw);
		deps[count++] = hw;
	}
	mutex_unlock(&srv->hw_lock);

	return count;
}

static int
rk_mpp_hw_abort_ccu_dependents(struct rk_mpp_hw *ccu,
			       const struct rk_mpp_cluster_recovery_result *group,
			       int result,
			       enum rk_mpp_activation_transition_reason reason)
{
	struct rk_mpp_hw *deps[RK_MPP_CORE_COUNTER_COUNT];
	u32 count;
	u32 i;
	int ret = 0;

	lockdep_assert_held(&ccu->ccu_recovery_lock);
	count = rk_mpp_hw_collect_ccu_dependents(ccu, deps,
						 ARRAY_SIZE(deps));

	for (i = 0; i < count; i++) {
		int abort_ret;

		rk_mpp_hw_abort_queued(deps[i], result, reason);
		abort_ret =
			rk_mpp_hw_abort_active_recovery_locked(deps[i], ccu,
							       result, reason,
							       group);
		if (abort_ret && !ret)
			ret = abort_ret;
		rk_mpp_hw_put(deps[i]);
	}

	return ret;
}

static void
rk_mpp_hw_abort_ccu_active_dependents(struct rk_mpp_hw *ccu,
				      struct rk_mpp_hw *skip, int result,
				      const struct rk_mpp_cluster_recovery_result *group)
{
	const enum rk_mpp_activation_transition_reason reason =
		RK_MPP_TRANSITION_CCU_DEPENDENT_ABORT;
	struct rk_mpp_hw *deps[RK_MPP_CORE_COUNTER_COUNT];
	u32 count;
	u32 i;

	lockdep_assert_held(&ccu->ccu_recovery_lock);
	count = rk_mpp_hw_collect_ccu_dependents(ccu, deps,
						 ARRAY_SIZE(deps));

	for (i = 0; i < count; i++) {
		if (deps[i] != skip)
			rk_mpp_hw_abort_active_recovery_locked(deps[i], ccu,
							       result, reason, group);
		rk_mpp_hw_put(deps[i]);
	}
}

static struct rk_mpp_hw *
rk_mpp_iommu_find_fault_hw(struct list_head *fault_hws,
			   struct iommu_domain *domain,
			   struct device *iommu_dev)
{
	struct rk_mpp_hw *fallback = NULL;
	struct rk_mpp_hw *hw;

	list_for_each_entry(hw, fault_hws, fault_link) {
		if (hw->iommu_domain != domain)
			continue;

		if (!fallback)
			fallback = hw;
		if (iommu_dev &&
		    (hw->dev == iommu_dev ||
		     (iommu_dev->of_node &&
		      hw->iommu_node == iommu_dev->of_node)))
			return hw;
	}

	/* A reported source must match exactly within a shared domain. */
	return iommu_dev ? NULL : fallback;
}

static struct rk_mpp_hw *
rk_mpp_hard_fault_owner(struct list_head *fault_hws,
			struct rk_mpp_hw *source, u32 descriptor_iova,
			bool descriptor_valid)
{
	struct rk_mpp_hw *fallback = NULL;
	struct rk_mpp_hw *hw;

	if (!source || !rk_mpp_rkvdec2_hard_ccu_enabled(source))
		return source;

	list_for_each_entry(hw, fault_hws, fault_link) {
		struct rk_mpp_job *job;
		unsigned long flags;
		bool active;
		bool exact;

		if (hw->iommu_domain != source->iommu_domain ||
		    hw->ccu_node != source->ccu_node ||
		    !rk_mpp_rkvdec2_hard_ccu_enabled(hw))
			continue;

		spin_lock_irqsave(&hw->lock, flags);
		job = rk_mpp_hw_active_job_locked(hw);
		active = job && READ_ONCE(rk_mpp_job_resources(job)->rkvdec_ccu_started);
		exact = active && descriptor_valid &&
			lower_32_bits(rk_mpp_job_resources(job)->rkvdec_link_iova) ==
			descriptor_iova;
		spin_unlock_irqrestore(&hw->lock, flags);

		if (!active)
			continue;
		if (exact)
			return hw;
		if (!fallback)
			fallback = hw;
	}

	/* Any active peer will force-stop and abort the whole HARD coordinator. */
	return fallback ?: source;
}

static bool rk_mpp_hard_fault_descriptor_iova(struct rk_mpp_hw *hw,
					      u32 *descriptor_iova)
{
	unsigned long flags;
	bool valid = false;

	if (!descriptor_iova || !rk_mpp_rkvdec2_hard_ccu_enabled(hw) ||
	    !rk_mpp_hw_reg_range_valid(hw, RK_MPP_RKVDEC_LINK_REGION,
				       RK_MPP_RKVDEC_LINK_CFG_ADDR_BASE,
				       sizeof(u32)))
		return false;

	/*
	 * The IOMMU callback races completion and timeout power-off.  Reading a
	 * gated RK3588 register file can stall the interconnect, so hold the same
	 * live-MMIO gate as the normal hard-IRQ dispatcher.
	 */
	raw_spin_lock_irqsave(&hw->regs_lock, flags);
	if (hw->regs_live_count) {
		*descriptor_iova = readl_relaxed(
			hw->regs[RK_MPP_RKVDEC_LINK_REGION] +
			RK_MPP_RKVDEC_LINK_CFG_ADDR_BASE);
		valid = true;
	}
	raw_spin_unlock_irqrestore(&hw->regs_lock, flags);

	return valid;
}

static int rk_mpp_iommu_fault_handler(struct iommu_domain *domain,
				      struct device *iommu_dev,
				      unsigned long iova, int status,
				      void *arg)
{
	struct rk_mpp_service *srv = arg;
	struct rk_mpp_hw *source = NULL;
	struct rk_mpp_hw *target = NULL;
	unsigned long flags;
	u32 descriptor_iova = 0;
	bool descriptor_valid = false;

	atomic_inc(&srv->iommu_fault_count);

	spin_lock_irqsave(&srv->fault_lock, flags);
	source = rk_mpp_iommu_find_fault_hw(&srv->fault_hws, domain,
					    iommu_dev);
	if (source) {
		target = source;
		descriptor_valid = rk_mpp_hard_fault_descriptor_iova(
			source, &descriptor_iova);
		target = rk_mpp_hard_fault_owner(&srv->fault_hws, source,
						 descriptor_iova, descriptor_valid);
		rk_mpp_hw_get(target);
		if (rk_mpp_hw_mark_iommu_fault(target))
			schedule_work(&target->iommu_fault_work);
		if (target != source)
			dev_err_ratelimited(source->dev,
					    "IOMMU fault iova %#lx status %#x descriptor %#x; recovering owner %s\n",
					    iova, status, descriptor_iova,
					    dev_name(target->dev));
		else
			dev_err_ratelimited(source->dev,
					    "IOMMU fault iova %#lx status %#x\n",
					    iova, status);
	}
	spin_unlock_irqrestore(&srv->fault_lock, flags);
	if (target)
		rk_mpp_debug_record_active(target, RK_MPP_DEBUG_IOMMU_FAULT,
					   -EIO, status, iova);

	if (!source) {
		pr_err_ratelimited("unmatched IOMMU fault iova %#lx status %#x\n",
				   iova, status);
		return -ENODEV;
	}
	rk_mpp_hw_put(target);

	return 0;
}

static int rk_mpp_iommu_register_fault_handler(struct rk_mpp_hw *hw)
{
	struct rk_mpp_service *srv = hw->srv;
	unsigned long flags;
	int ret;

	hw->iommu_domain = iommu_get_domain_for_dev(hw->dev);
	if (!hw->iommu_domain)
		return 0;

	/*
	 * Publish the lookup entry before the provider can invoke the callback.
	 * Provider identity must also be visible before making that callback
	 * callable, including a pending-fault replay performed by the setter.
	 */
	spin_lock_irqsave(&srv->fault_lock, flags);
	list_add_tail(&hw->fault_link, &srv->fault_hws);
	spin_unlock_irqrestore(&srv->fault_lock, flags);

	WRITE_ONCE(hw->iommu_provider, RK_MPP_IOMMU_ROCKCHIP);
	ret = rockchip_iommu_set_fault_handler(hw->dev,
					       rk_mpp_iommu_fault_handler, srv);
	if (ret == -ENODEV) {
		WRITE_ONCE(hw->iommu_provider, RK_MPP_IOMMU_VSI);
		ret = vsi_iommu_set_fault_handler(hw->dev,
						  rk_mpp_iommu_fault_handler,
						  srv);
	}
	if (ret) {
		WRITE_ONCE(hw->iommu_provider, RK_MPP_IOMMU_NONE);
		spin_lock_irqsave(&srv->fault_lock, flags);
		list_del_init(&hw->fault_link);
		spin_unlock_irqrestore(&srv->fault_lock, flags);
		return dev_err_probe(hw->dev, ret,
				     "no supported unregisterable IOMMU fault handler\n");
	}
	hw->iommu_fault_handler_registered = true;

	return 0;
}

static int
rk_mpp_iommu_unregister_fault_handler(struct rk_mpp_hw *hw,
				      bool dma_quiesced)
{
	struct rk_mpp_service *srv = hw->srv;
	enum rk_mpp_iommu_provider provider = hw->iommu_provider;
	unsigned long flags;
	int ret;

	if (!hw->iommu_fault_handler_registered)
		return 0;

	/*
	 * Reverse registration: stop future callbacks, drain any callback that
	 * already snapshotted the handler while fault_link is still visible,
	 * then unpublish the lookup entry and finish its refresh owner work.
	 */
	switch (provider) {
	case RK_MPP_IOMMU_ROCKCHIP:
		ret = rockchip_iommu_set_fault_handler(hw->dev, NULL, NULL);
		break;
	case RK_MPP_IOMMU_VSI:
		ret = vsi_iommu_set_fault_handler(hw->dev, NULL, NULL);
		break;
	default:
		ret = -ENODEV;
		break;
	}
	if (ret) {
		dev_err(hw->dev, "failed to clear IOMMU fault handler: %pe\n",
			ERR_PTR(ret));
		return ret;
	}

	if (provider == RK_MPP_IOMMU_VSI)
		ret = vsi_iommu_sync_fault_handler(hw->dev);
	else
		ret = rockchip_iommu_sync_fault_handler(hw->dev);
	if (ret) {
		dev_err(hw->dev, "failed to synchronize IOMMU fault handler: %pe\n",
			ERR_PTR(ret));
		return ret;
	}

	spin_lock_irqsave(&srv->fault_lock, flags);
	if (!list_empty(&hw->fault_link))
		list_del_init(&hw->fault_link);
	spin_unlock_irqrestore(&srv->fault_lock, flags);

	flush_work(&hw->iommu_fault_work);
	if (provider == RK_MPP_IOMMU_VSI && dma_quiesced)
		vsi_iommu_clear_fault(hw->dev);
	WRITE_ONCE(hw->iommu_provider, RK_MPP_IOMMU_NONE);
	hw->iommu_fault_handler_registered = false;

	return 0;
}

static int rk_mpp_job_store_result_word(struct rk_mpp_job *job, u32 offset,
					u32 value)
{
	const struct rk_mpp_reg_image *image = rk_mpp_job_sealed_image(job);
	const struct mpp_request req = {
		.offset = offset,
		.size = sizeof(value),
	};
	struct rk_mpp_reg_region *region;
	u32 region_index;
	u32 region_offset;

	if (offset % sizeof(u32))
		return -EINVAL;
	if (IS_ERR(image))
		return PTR_ERR(image);
	if (rk_mpp_job_request_reg_region(job, &req, &region_index,
					  &region_offset))
		return -EINVAL;

	region = &job->reg_result.regions[region_index];
	if (!region->regs || region_offset >= region->reg_bytes)
		return -EINVAL;

	region->regs[region_offset / sizeof(u32)] = value;
	return 0;
}

static int rk_mpp_job_validate_readbacks(
	struct rk_mpp_job *job, const struct rk_mpp_reg_image *image,
	struct rk_mpp_hw *hw)
{
	int ret;
	u32 i;

	for (i = 0; i < image->read_req_count; i++) {
		const struct mpp_request *req = &image->read_reqs[i];
		u32 region_index;
		u32 region_offset;

		if (rk_mpp_job_is_rkvdec_perf_read(job, req)) {
			ret = rk_mpp_request_check_rkvdec_perf_span(req);
			if (ret)
				return ret;
			if (!rk_mpp_hw_reg_range_valid(hw, 0,
						       RK_MPP_RKVDEC_PERF_SEL_BASE,
						       4 * sizeof(u32)))
				return -EOPNOTSUPP;
			continue;
		}

		ret = rk_mpp_job_request_reg_region(job, req, &region_index,
						    &region_offset);
		if (ret)
			return ret;
		if (!rk_mpp_hw_reg_range_valid(hw, region_index,
					       region_offset, req->size))
			return -EOPNOTSUPP;
	}

	return 0;
}

static int rk_mpp_job_validate_write_regs(
	struct rk_mpp_job *job, const struct rk_mpp_reg_image *image,
	u32 start_offset)
{
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	bool start_seen = false;
	u32 i;

	for (i = 0; i < job->req_cnt; i++) {
		const struct mpp_request *req = &job->reqs[i].req;
		const struct rk_mpp_reg_region *region;
		u32 region_index;
		u32 region_offset;
		u32 offset;
		u32 end;
		int ret;

		if (req->cmd != MPP_CMD_SET_REG_WRITE || !req->size)
			continue;
		ret = rk_mpp_job_request_reg_region(job, req, &region_index,
						    &region_offset);
		if (ret)
			return ret;
		region = &image->regions[region_index];
		if (region_offset > region->reg_bytes ||
		    req->size > region->reg_bytes - region_offset)
			return -EINVAL;
		if (!rk_mpp_hw_reg_range_valid(hw, region_index,
					       region_offset, req->size))
			return -EINVAL;

		end = req->offset + req->size;
		for (offset = req->offset; offset < end; offset += sizeof(u32)) {
			if (offset == start_offset) {
				start_seen = true;
				break;
			}
		}
	}

	return start_seen ? 0 : -EINVAL;
}

static bool rk_mpp_job_write_span_covers(const struct rk_mpp_job *job,
					 u32 offset)
{
	u32 i;

	for (i = 0; i < job->req_cnt; i++) {
		const struct mpp_request *req = &job->reqs[i].req;

		if (req->cmd != MPP_CMD_SET_REG_WRITE)
			continue;
		if (offset >= req->offset && offset - req->offset < req->size)
			return true;
	}

	return false;
}

/*
 * Program one kernel-answered word from the validated image when no
 * SET_REG_WRITE span carries it.  A word the image does not reach is the
 * validated empty value, zero.  @written has one bit per register block the
 * job's spans program; a block the job leaves alone altogether (only the AV1
 * L2 cache can be, the start word pins the others) is not touched here
 * either.
 */
static void rk_mpp_job_write_owned_word(struct rk_mpp_job *job,
					const struct rk_mpp_reg_image *image,
					u32 index, u32 start_offset,
					u32 written)
{
	struct rk_mpp_activation_resources *resources =
		rk_mpp_job_resources(job);
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	const struct mpp_request req = {
		.offset = index * sizeof(u32),
		.size = sizeof(u32),
	};
	const struct rk_mpp_reg_region *region;
	u32 region_index;
	u32 region_offset;
	u32 value = 0;

	/* The span loop wrote it, or holds it back as the start value. */
	if (req.offset == start_offset ||
	    rk_mpp_job_write_span_covers(job, req.offset))
		return;
	if (rk_mpp_job_request_reg_region(job, &req, &region_index,
					  &region_offset))
		return;
	if (!(written & BIT(region_index)))
		return;
	/* The AV1 AFBC block is programmed from the kernel's own config. */
	if (job->client_type == RK_MPP_DEVICE_AV1DEC &&
	    region_index == RK_MPP_AV1_AFBC_REGION)
		return;
	if (!rk_mpp_hw_reg_range_valid(hw, region_index, region_offset,
				       sizeof(u32)))
		return;

	region = &image->regions[region_index];
	if (region_offset + sizeof(u32) <= region->reg_bytes)
		value = region->regs[region_offset / sizeof(u32)];
	if (job->client_type == RK_MPP_DEVICE_RKVENC &&
	    index == RK_MPP_RKVENC_DCHS_WORD &&
	    resources->rkvenc_dchs_override_valid)
		value = resources->rkvenc_dchs_value;

	writel_relaxed(value, hw->regs[region_index] + region_offset);
}

static void rk_mpp_job_write_owned_table(struct rk_mpp_job *job,
					 const struct rk_mpp_reg_image *image,
					 const struct rk_mpp_trans_table *table,
					 u32 base_words, u32 start_offset,
					 u32 written)
{
	u32 i;

	for (i = 0; i < table->count; i++)
		rk_mpp_job_write_owned_word(job, image,
					    base_words + table->regs[i],
					    start_offset, written);
}

/*
 * Translation and provenance checks run on the job-private image, while the
 * span loop in rk_mpp_job_write_regs() programs only the words userspace
 * chose to send, and nothing scrubs a core's register file between jobs.  A
 * word left out of every span would therefore keep what the previous job on
 * this core programmed: an IOVA this job neither validated nor retains,
 * possibly of another session's still-mapped buffer.
 *
 * Close that by making the words the kernel answers for a function of the
 * image alone: the format selector that chose the address table (a stale
 * selector would make the hardware consult a table that was never checked),
 * every register of that table and of the custom table, the encoder's
 * dual-core handshake word, and the AV1 words the AFBC decision is taken
 * from.  Other registers a job omits keep their previous value, as in the
 * BSP; they carry no address.
 */
static int rk_mpp_job_write_owned_regs(struct rk_mpp_job *job,
				       const struct rk_mpp_reg_image *image,
				       u32 start_offset, u32 written)
{
	const struct rk_mpp_trans_table custom = {
		.regs = job->trans_table,
		.count = min_t(u32, job->trans_count,
			       ARRAY_SIZE(job->trans_table)),
	};
	u32 pp_config = 0;
	u32 fmt = 0;
	u32 i;

	rk_mpp_job_write_owned_table(job, image, &custom, 0, start_offset,
				     written);

	switch (job->client_type) {
	case RK_MPP_DEVICE_AV1DEC:
		for (i = 0; i < ARRAY_SIZE(rk_mpp_av1_tables); i++) {
			const struct rk_mpp_reg_region_desc *region =
				&rk_mpp_av1_reg_layout.regions[i];

			rk_mpp_job_write_owned_table(job, image,
						     &rk_mpp_av1_tables[i],
						     region->abi_offset /
						     sizeof(u32),
						     start_offset, written);
		}
		/*
		 * The post-processor word decides whether the kernel programs
		 * the AFBC block, and the geometry words size the output that
		 * block is then given.  A stale tile mode could run the block
		 * on an earlier job's addresses; stale geometry could outgrow
		 * the span the output buffer was checked against.
		 */
		rk_mpp_job_write_owned_word(job, image,
					    RK_MPP_AV1_PP_CONFIG_WORD,
					    start_offset, written);
		if (image->reg_words > RK_MPP_AV1_PP_CONFIG_WORD)
			pp_config = image->regs[RK_MPP_AV1_PP_CONFIG_WORD];
		if ((pp_config & RK_MPP_AV1_PP_TILE_MASK) !=
		    RK_MPP_AV1_PP_TILE_16X16)
			return 0;
		rk_mpp_job_write_owned_table(job, image,
					     &rk_mpp_av1_afbc_geometry, 0,
					     start_offset, written);
		return 0;
	case RK_MPP_DEVICE_RKVDEC:
		if (image->reg_words > RK_MPP_RKVDEC_REG_FMT)
			fmt = image->regs[RK_MPP_RKVDEC_REG_FMT] & 0x3ff;
		if (fmt >= ARRAY_SIZE(rk_mpp_rkvdec_tables))
			return -EINVAL;

		rk_mpp_job_write_owned_word(job, image, RK_MPP_RKVDEC_REG_FMT,
					    start_offset, written);
		rk_mpp_job_write_owned_table(job, image,
					     &rk_mpp_rkvdec_tables[fmt], 0,
					     start_offset, written);
		return 0;
	case RK_MPP_DEVICE_RKVENC:
		if (image->reg_words > RK_MPP_RKVENC_FMT_WORD)
			fmt = image->regs[RK_MPP_RKVENC_FMT_WORD] &
			      RK_MPP_RKVENC_FMT_MASK;

		rk_mpp_job_write_owned_word(job, image, RK_MPP_RKVENC_FMT_WORD,
					    start_offset, written);
		rk_mpp_job_write_owned_word(job, image, RK_MPP_RKVENC_DCHS_WORD,
					    start_offset, written);
		rk_mpp_job_write_owned_table(job, image,
					     &rk_mpp_rkvenc_pic_tables[fmt],
					     RK_MPP_RKVENC_PIC_BASE_WORDS,
					     start_offset, written);
		rk_mpp_job_write_owned_table(job, image,
					     &rk_mpp_rkvenc_osd_tables[fmt],
					     RK_MPP_RKVENC_OSD_BASE_WORDS,
					     start_offset, written);
		return 0;
	default:
		return -EINVAL;
	}
}

static int rk_mpp_job_write_regs(
	struct rk_mpp_job *job, const struct rk_mpp_reg_image *image,
	u32 start_offset, u32 *start_value, bool *start_seen)
{
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	u32 written = 0;
	u32 i;

	*start_seen = false;

	/* Task-register writes land in the core's own register file. */
	rk_mpp_hw_assert_powered(hw);
	for (i = 0; i < job->req_cnt; i++) {
		const struct mpp_request *req = &job->reqs[i].req;
		const struct rk_mpp_reg_region *region;
		u32 region_index;
		u32 region_offset;
		u32 offset;
		u32 end;
		int ret;

		if (req->cmd != MPP_CMD_SET_REG_WRITE || !req->size)
			continue;
		ret = rk_mpp_job_request_reg_region(job, req, &region_index,
						    &region_offset);
		if (ret)
			return ret;
		region = &image->regions[region_index];
		if (region_offset > region->reg_bytes ||
		    req->size > region->reg_bytes - region_offset)
			return -EINVAL;
		if (!rk_mpp_hw_reg_range_valid(hw, region_index,
					       region_offset, req->size))
			return -EINVAL;
		written |= BIT(region_index);

		end = req->offset + req->size;
		for (offset = req->offset; offset < end; offset += sizeof(u32)) {
			u32 local = region_offset + offset - req->offset;
			u32 value = region->regs[local / sizeof(u32)];
			struct rk_mpp_activation_resources *resources =
				rk_mpp_job_resources(job);

			/*
			 * AV1 AFBC control is derived from the validated VCD
			 * image below.  Never let a raw sparse-class request
			 * overwrite those kernel-owned addresses afterward.
			 */
			if (job->client_type == RK_MPP_DEVICE_AV1DEC &&
			    region_index == RK_MPP_AV1_AFBC_REGION)
				continue;
			if (job->client_type == RK_MPP_DEVICE_RKVENC &&
			    region_index == 0 &&
			    local / sizeof(u32) == RK_MPP_RKVENC_DCHS_WORD &&
			    resources->rkvenc_dchs_override_valid)
				value = resources->rkvenc_dchs_value;
			if (offset == start_offset) {
				*start_value = value;
				*start_seen = true;
				continue;
			}

			writel_relaxed(value, hw->regs[region_index] + local);
		}
	}

	return rk_mpp_job_write_owned_regs(job, image, start_offset, written);
}

static void rk_mpp_rkvdec2_read_perf_sel(struct rk_mpp_job *job,
					 const struct mpp_request *req)
{
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	u32 *values = job->reg_result.rkvdec_perf_sel;
	u32 start = (req->offset - RK_MPP_RKVDEC_PERF_SEL_OFFSET) / sizeof(u32);
	u32 end = start + req->size / sizeof(u32);
	u32 i;

	for (i = start; i < end; i += 3) {
		u32 sel0 = i;
		u32 sel1 = i + 1 < end ? i + 1 : 0;
		u32 sel2 = i + 2 < end ? i + 2 : 0;
		u32 val = RK_MPP_RKVDEC_SET_PERF_SEL(sel0, sel1, sel2);

		writel_relaxed(val, hw->regs[0] + RK_MPP_RKVDEC_PERF_SEL_BASE);
		values[sel0] =
			readl_relaxed(hw->regs[0] + RK_MPP_RKVDEC_SEL_VAL0_BASE);
		if (sel1)
			values[sel1] =
				readl_relaxed(hw->regs[0] +
					      RK_MPP_RKVDEC_SEL_VAL1_BASE);
		if (sel2)
			values[sel2] =
				readl_relaxed(hw->regs[0] +
					      RK_MPP_RKVDEC_SEL_VAL2_BASE);
	}
}

static int rk_mpp_job_read_regs(struct rk_mpp_job *job)
{
	const struct rk_mpp_reg_image *image = rk_mpp_job_sealed_image(job);
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	u32 i;
	int ret;

	if (IS_ERR(image))
		return PTR_ERR(image);

	for (i = 0; i < image->read_req_count; i++) {
		const struct mpp_request *req = &image->read_reqs[i];
		struct rk_mpp_reg_region *region;
		u32 region_index;
		u32 region_offset;
		u32 offset;
		u32 end;

		if (rk_mpp_job_is_rkvdec_perf_read(job, req)) {
			ret = rk_mpp_request_check_rkvdec_perf_span(req);
			if (ret)
				return ret;
			if (!rk_mpp_hw_reg_range_valid(hw, 0,
						       RK_MPP_RKVDEC_PERF_SEL_BASE,
						       4 * sizeof(u32)))
				return -EOPNOTSUPP;
			rk_mpp_rkvdec2_read_perf_sel(job, req);
			continue;
		}

		ret = rk_mpp_job_request_reg_region(job, req, &region_index,
						    &region_offset);
		if (ret)
			return ret;
		region = &job->reg_result.regions[region_index];
		if (region_offset > region->reg_bytes ||
		    req->size > region->reg_bytes - region_offset)
			return -EINVAL;
		if (!rk_mpp_hw_reg_range_valid(hw, region_index,
					       region_offset, req->size))
			return -EOPNOTSUPP;

		end = req->offset + req->size;
		for (offset = req->offset; offset < end; offset += sizeof(u32)) {
			u32 local = region_offset + offset - req->offset;

			region->regs[local / sizeof(u32)] =
				readl_relaxed(hw->regs[region_index] + local);
		}
	}

	return 0;
}

static void rk_mpp_rkvdec2_prepare_ccu_regs(struct rk_mpp_job *job)
{
	struct rk_mpp_reg_image *image = &job->reg_builder.image;
	struct rk_mpp_session *session = job->session;
	u32 width;
	u32 height;
	u32 bitdepth;
	u32 timeout;
	u32 session_id;

	if (rk_mpp_reg_builder_require_open(job))
		return;

	if (job->client_type != RK_MPP_DEVICE_RKVDEC || !job->current_activation->selected_hw ||
	    !job->current_activation->selected_hw->ccu_node)
		return;

	session_id = session->id & (RK_MPP_RKVDEC_FILM_IDX_MASK >>
				    RK_MPP_RKVDEC_FILM_IDX_SHIFT);
	if (image->reg_words > RK_MPP_RKVDEC_CORE_CTRL_WORD) {
		u32 val = image->regs[RK_MPP_RKVDEC_CORE_CTRL_WORD];

		val &= ~RK_MPP_RKVDEC_FILM_IDX_MASK;
		val |= (session_id << RK_MPP_RKVDEC_FILM_IDX_SHIFT) &
		       RK_MPP_RKVDEC_FILM_IDX_MASK;
		image->regs[RK_MPP_RKVDEC_CORE_CTRL_WORD] = val;
	}

	if (image->reg_words > RK_MPP_RKVDEC_EN_MODE_WORD)
		image->regs[RK_MPP_RKVDEC_EN_MODE_WORD] |=
			RK_MPP_RKVDEC_CCU_TIMEOUT_DISABLE;

	if (image->reg_words <= RK_MPP_RKVDEC_TIMEOUT_THRESHOLD_WORD)
		return;

	width = lower_32_bits(job->codec_info[RK_MPP_DEC_INFO_WIDTH].val);
	height = lower_32_bits(job->codec_info[RK_MPP_DEC_INFO_HEIGHT].val);
	bitdepth = lower_32_bits(job->codec_info[RK_MPP_DEC_INFO_BITDEPTH].val);

	timeout = rk_mpp_rkvdec2_ccu_timeout_threshold(width, height, bitdepth);
	image->regs[RK_MPP_RKVDEC_TIMEOUT_THRESHOLD_WORD] = timeout;
}

static int rk_mpp_rkvenc2_program_watchdog(struct rk_mpp_hw *hw)
{
	struct clk *core_clk;
	unsigned long core_rate;
	u32 resolution;
	u32 watchdog;

	if (!rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVENC_WATCHDOG_BASE,
				       sizeof(u32)) ||
	    !rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVENC_RESOLUTION_BASE,
				       sizeof(u32)))
		return -ENODEV;

	core_clk = rk_mpp_hw_find_clk(hw, "clk_core");
	if (!core_clk)
		return -ENODEV;
	core_rate = clk_get_rate(core_clk);
	if (!core_rate)
		return -EINVAL;

	watchdog = readl_relaxed(hw->regs[0] + RK_MPP_RKVENC_WATCHDOG_BASE);
	resolution = readl_relaxed(hw->regs[0] + RK_MPP_RKVENC_RESOLUTION_BASE);
	watchdog = rk_mpp_rkvenc2_watchdog_threshold(watchdog, resolution, core_rate);
	writel_relaxed(watchdog, hw->regs[0] + RK_MPP_RKVENC_WATCHDOG_BASE);

	return 0;
}

static int rk_mpp_rkvenc2_validate(
	struct rk_mpp_job *job, const struct rk_mpp_reg_image *image)
{
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	int ret;

	if (hw->irq < 0 || !hw->regs[0])
		return -ENODEV;
	if (!rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVENC_START_BASE,
				       sizeof(u32)) ||
	    !rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVENC_WATCHDOG_BASE,
				       sizeof(u32)) ||
	    !rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVENC_RESOLUTION_BASE,
				       sizeof(u32)) ||
	    !rk_mpp_hw_find_clk(hw, "clk_core"))
		return -ENODEV;

	ret = rk_mpp_job_validate_readbacks(job, image, hw);
	if (ret)
		return ret;

	return rk_mpp_job_validate_write_regs(job, image,
					      RK_MPP_RKVENC_START_BASE);
}

static int rk_mpp_rkvenc2_publish_and_start(struct rk_mpp_job *job,
					    u64 generation,
					    u32 start_value)
{
	const struct rk_mpp_reg_image *image = rk_mpp_job_sealed_image(job);
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	int ret;

	lockdep_assert_held(&hw->run_lock);
	if (IS_ERR(image))
		return PTR_ERR(image);
	rk_mpp_hw_schedule_timeout(hw);
	ret = rk_mpp_hw_publish_register_lease(hw, generation);
	if (ret) {
		rk_mpp_hw_cancel_timeout(hw);
		return ret;
	}
	/* Publish the register image and watchdog generation before START. */
	wmb();
	writel(start_value, hw->regs[0] + RK_MPP_RKVENC_START_BASE);

	return 0;
}

static int rk_mpp_rkvenc2_submit(
	struct rk_mpp_job *job, const struct rk_mpp_reg_image *image)
{
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_hw *hw = rk_mpp_job_get_hw(job);
	u32 start_value = 0;
	bool cleared;
	struct mutex *dchs_lock = NULL;
	bool finished;
	bool start_seen;
	bool irq_disabled;
	bool quarantined;
	u64 generation;
	int ret;

	if (!hw)
		return READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
	if (hw->irq < 0 || !hw->regs[0]) {
		ret = -ENODEV;
		goto out_put_hw;
	}
	if (!rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVENC_START_BASE,
				       sizeof(u32))) {
		ret = -ENODEV;
		goto out_put_hw;
	}

	ret = rk_mpp_job_validate_readbacks(job, image, hw);
	if (ret)
		goto out_put_hw;

	mutex_lock(&hw->run_lock);
	if (READ_ONCE(job->current_activation->selected_hw) != hw ||
	    READ_ONCE(job->canceled)) {
		ret = READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
		goto err_unlock;
	}
	ret = rk_mpp_hw_begin_active_job(hw, job, &generation);
	if (ret)
		goto err_unlock;

	ret = rk_mpp_hw_power_on(hw);
	if (ret)
		goto err_clear_active;
	if (!rk_mpp_hw_usable(hw) || READ_ONCE(job->canceled)) {
		ret = READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
		goto err_power_off;
	}

	if (rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVENC_CLR_BASE, sizeof(u32))) {
		writel_relaxed(0x2, hw->regs[0] + RK_MPP_RKVENC_CLR_BASE);
		udelay(5);
		writel_relaxed(0x0, hw->regs[0] + RK_MPP_RKVENC_CLR_BASE);
	}

	/*
	 * This job owns the active slot from here on, but the core is not
	 * running yet, so any interrupt status still asserted belongs to the
	 * previous frame and would be serviced against this job -- pushing its
	 * trailing slice records into this job's fifo and shifting every
	 * subsequent record, which userspace sees as frame-framing corruption.
	 * A trailing status can survive its own frame: read_slice_len() merges
	 * and clears a late status only when it carries INT_DONE, and the
	 * ONESHOT line stays masked until that frame's threaded handler has
	 * already completed.  Drop it now, while the core is held clear and
	 * cannot re-raise; a delivery that still arrives before the start
	 * write then reads an empty status and is ignored as IRQ_NONE.
	 */
	if (rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVENC_INT_STA_BASE,
				      sizeof(u32)) &&
	    rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVENC_INT_CLR_BASE,
				      sizeof(u32))) {
		u32 stale = readl_relaxed(hw->regs[0] +
					  RK_MPP_RKVENC_INT_STA_BASE);

		if (stale)
			writel(stale,
			       hw->regs[0] + RK_MPP_RKVENC_INT_CLR_BASE);
	}

	if (rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVENC_COUNTER_CLR_BASE,
				      sizeof(u32)))
		writel_relaxed(0x2, hw->regs[0] + RK_MPP_RKVENC_COUNTER_CLR_BASE);

	/*
	 * A producer completion runs on another core's IRQ thread. Keep its
	 * DCHS release, reset, and power-off outside the interval in which this
	 * consumer copies the producer's TX id and makes RXE live in hardware.
	 */
	dchs_lock = rk_mpp_rkvenc2_dchs_lifecycle_lock(job);
	ret = rk_mpp_rkvenc2_dchs_patch(job);
	if (ret)
		goto err_power_off;

	ret = rk_mpp_job_write_regs(job, image, RK_MPP_RKVENC_START_BASE,
				    &start_value, &start_seen);
	if (ret)
		goto err_power_off;
	if (!start_seen) {
		ret = -EINVAL;
		goto err_power_off;
	}
	ret = rk_mpp_rkvenc2_program_watchdog(hw);
	if (ret)
		goto err_power_off;
	if (!rk_mpp_hw_usable(hw) || READ_ONCE(job->canceled)) {
		ret = READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
		goto err_power_off;
	}

	ret = rk_mpp_rkvenc2_publish_and_start(job, generation, start_value);
	if (ret)
		goto err_power_off;
	rk_mpp_count_started_core(job);
	rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
	mutex_unlock(&hw->run_lock);
	rk_mpp_hw_put(hw);

	return 0;

err_power_off:
	rk_mpp_rkvenc2_dchs_release(job);
	/*
	 * The encoder's hard IRQ handler takes a temporary job reference and
	 * reads core MMIO.  Drain it before gating the clocks or dropping the
	 * active-slot reference: otherwise it can touch a powered-off register
	 * window, or its put can be the last one and run the sleeping dma-buf
	 * teardown from hardirq context.  _nosync is required -- disable_irq()
	 * would wait for the threaded handler, which takes the run_lock we
	 * already hold.
	 */
	irq_disabled = rk_mpp_hw_disable_irq_nosync(hw);
	rk_mpp_hw_synchronize_hardirq(hw);
	rk_mpp_hw_power_off(hw);
	cleared = rk_mpp_hw_clear_active_job(hw, job,
					     RK_MPP_TRANSITION_START_FAILURE, NULL, &claim);
	if (WARN_ON_ONCE(!cleared)) {
		rk_mpp_hw_handle_reset_failure(hw, -EUCLEAN);
		ret = 0;
	} else {
		finished = rk_mpp_activation_finish_observed_terminal(hw, NULL,
								      &claim,
			RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED,
			0, false, 0);
		if (WARN_ON_ONCE(!finished)) {
			quarantined =
				rk_mpp_activation_claim_quarantine(hw, NULL, &claim,
								   -EUCLEAN, 0, NULL,
								   0, NULL);
			WARN_ON_ONCE(!quarantined);
			ret = 0;
		} else {
			WARN_ON_ONCE(!rk_mpp_activation_claim_put(&claim));
		}
	}
	rk_mpp_hw_enable_irq(hw, irq_disabled);
	rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
	mutex_unlock(&hw->run_lock);
	rk_mpp_hw_put(hw);
	return ret;
err_clear_active:
	irq_disabled = rk_mpp_hw_disable_irq_nosync(hw);
	rk_mpp_hw_synchronize_hardirq(hw);
	cleared = rk_mpp_hw_clear_active_job(hw, job,
					     RK_MPP_TRANSITION_START_FAILURE, NULL, &claim);
	if (WARN_ON_ONCE(!cleared)) {
		rk_mpp_hw_handle_reset_failure(hw, -EUCLEAN);
		ret = 0;
	} else {
		finished = rk_mpp_activation_finish_observed_terminal(hw, NULL,
								      &claim,
			RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED,
			0, false, 0);
		if (WARN_ON_ONCE(!finished)) {
			quarantined =
				rk_mpp_activation_claim_quarantine(hw, NULL, &claim,
								   -EUCLEAN, 0, NULL,
								   0, NULL);
			WARN_ON_ONCE(!quarantined);
			ret = 0;
		} else {
			WARN_ON_ONCE(!rk_mpp_activation_claim_put(&claim));
		}
	}
	rk_mpp_hw_enable_irq(hw, irq_disabled);
err_unlock:
	mutex_unlock(&hw->run_lock);
out_put_hw:
	rk_mpp_hw_put(hw);
	return ret;
}

/*
 * Queue one slice record, by the vendor driver's rule: the last free slot is
 * kept for the final record, of which there is one per frame, and a record that
 * finds no room is merged into the next one stored.  A slow reader then gets
 * coarser slices, but the byte count stays exact and the stream always ends.
 */
static void rk_mpp_job_push_rkvenc_slice(struct rk_mpp_job *job, u32 value)
{
	unsigned long flags;
	bool last;

	spin_lock_irqsave(&job->rkvenc_slice_lock, flags);
	last = (value & RK_MPP_RKVENC_SLICE_LAST) && !job->rkvenc_slice_done;
	value = (value & ~RK_MPP_RKVENC_SLICE_LAST) + job->rkvenc_slice_carry;
	if (last || kfifo_avail(&job->rkvenc_slice_fifo) > 1) {
		job->rkvenc_slice_carry = 0;
		if (last) {
			job->rkvenc_slice_done = true;
			value |= RK_MPP_RKVENC_SLICE_LAST;
		}
		kfifo_in(&job->rkvenc_slice_fifo, &value, 1);
	} else {
		job->rkvenc_slice_carry = value;
	}
	spin_unlock_irqrestore(&job->rkvenc_slice_lock, flags);
}

static bool rk_mpp_rkvenc2_read_slice_len(struct rk_mpp_hw *hw,
					  struct rk_mpp_job *job,
					  u32 *irq_status)
{
	u32 sli_num;
	u32 new_irq_status;
	bool last;
	bool queued = false;
	u32 i;

	if (!job->rkvenc_slice_mode)
		return false;
	if (!rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVENC_SLICE_NUM_BASE,
				       sizeof(u32)) ||
	    !rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVENC_SLICE_LEN_BASE,
				       sizeof(u32)))
		return false;

	sli_num = readl_relaxed(hw->regs[0] + RK_MPP_RKVENC_SLICE_NUM_BASE) &
		  RK_MPP_RKVENC_SLICE_NUM_MASK;
	new_irq_status = readl_relaxed(hw->regs[0] + RK_MPP_RKVENC_INT_STA_BASE);
	if (new_irq_status != *irq_status &&
	    (new_irq_status & RK_MPP_RKVENC_INT_DONE)) {
		*irq_status |= new_irq_status;
		sli_num = readl_relaxed(hw->regs[0] +
					RK_MPP_RKVENC_SLICE_NUM_BASE) &
			  RK_MPP_RKVENC_SLICE_NUM_MASK;
		if (rk_mpp_hw_reg_range_valid(hw, 0,
					       RK_MPP_RKVENC_INT_CLR_BASE,
					       sizeof(u32)))
			writel(new_irq_status,
			       hw->regs[0] + RK_MPP_RKVENC_INT_CLR_BASE);
	}

	last = *irq_status & RK_MPP_RKVENC_INT_END;
	for (i = 0; i < sli_num; i++) {
		u32 value = readl_relaxed(hw->regs[0] +
					  RK_MPP_RKVENC_SLICE_LEN_BASE);

		last |= value & RK_MPP_RKVENC_SLICE_LAST;
		if (last && i == sli_num - 1)
			value |= RK_MPP_RKVENC_SLICE_LAST;

		rk_mpp_job_push_rkvenc_slice(job, value);
		queued = true;
	}

	if (last && !rk_mpp_job_rkvenc_slice_done(job)) {
		u32 value = RK_MPP_RKVENC_SLICE_LAST;

		rk_mpp_job_push_rkvenc_slice(job, value);
		queued = true;
	}

	return queued || rk_mpp_job_rkvenc_slice_ready(job);
}

static u32 rk_mpp_rkvenc2_advance_bs_write(u32 write, u32 top, u32 bottom)
{
	u32 next;

	if (check_add_overflow(write, 128U, &next) || next >= top)
		return bottom;

	return next;
}

static bool rk_mpp_rkvenc2_irq_needs_reset(u32 irq_status)
{
	return irq_status & RK_MPP_RKVENC_RESET_MASK;
}

static u32 rk_mpp_rkvdec2_decoded_length(u32 dec_get, u32 stream_addr)
{
	return (dec_get - stream_addr) << 10;
}

static bool
rk_mpp_rkvenc2_handle_bs_overflow(struct rk_mpp_hw *hw,
				  struct rk_mpp_job *job)
{
	u32 bottom;
	u32 read;
	u32 state;
	u32 top;
	u32 write;

	if (!rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVENC_BS_TOP_BASE,
				       sizeof(u32)) ||
	    !rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVENC_BS_BOTTOM_BASE,
				       sizeof(u32)) ||
	    !rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVENC_BS_READ_BASE,
				       sizeof(u32)) ||
	    !rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVENC_BS_WRITE_BASE,
				       sizeof(u32)) ||
	    !rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVENC_BS_STATE_BASE,
				       sizeof(u32)))
		return false;

	read = readl_relaxed(hw->regs[0] + RK_MPP_RKVENC_BS_READ_BASE);
	state = readl_relaxed(hw->regs[0] + RK_MPP_RKVENC_BS_STATE_BASE);
	top = readl_relaxed(hw->regs[0] + RK_MPP_RKVENC_BS_TOP_BASE);
	bottom = readl_relaxed(hw->regs[0] + RK_MPP_RKVENC_BS_BOTTOM_BASE);
	write = rk_mpp_rkvenc2_advance_bs_write(state, top, bottom);
	writel_relaxed(write, hw->regs[0] + RK_MPP_RKVENC_BS_WRITE_BASE);

	dev_warn_ratelimited(hw->dev,
			     "job %u bitstream overflow [%#x %#x %#x %#x]\n",
			     job->id, top, bottom, write, read);

	return true;
}

static irqreturn_t
rk_mpp_rkvenc2_irq(struct rk_mpp_hw *hw,
		   const struct rk_mpp_irq_register_lease *lease)
{
	u32 status;

	if (!rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVENC_INT_STA_BASE,
				       sizeof(u32)))
		return IRQ_NONE;

	status = readl_relaxed(hw->regs[0] + RK_MPP_RKVENC_INT_STA_BASE);
	if (!status)
		return IRQ_NONE;
	atomic_inc(&hw->srv->irq_count);

	if (rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVENC_INT_CLR_BASE,
				      sizeof(u32)))
		writel(status, hw->regs[0] + RK_MPP_RKVENC_INT_CLR_BASE);
	if ((status & RK_MPP_RKVENC_INT_WATCHDOG) &&
	    rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVENC_INT_MASK_BASE,
				      sizeof(u32)))
		writel(RK_MPP_RKVENC_INT_WATCHDOG,
		       hw->regs[0] + RK_MPP_RKVENC_INT_MASK_BASE);

	rk_mpp_hw_record_irq_status(hw, lease, status);

	/* Slice/overflow processing may notify or log, so it belongs in thread. */
	return IRQ_WAKE_THREAD;
}

/*
 * Drain any interrupt status the encoder latched after the top half sampled
 * it, while the clocks are still running.
 *
 * INT_CLR is write-1-to-clear (BSP mpp_rkvenc2.c writes 0xffffffff to it on
 * reset), so the top half's writel(status, INT_CLR) clears exactly the bits it
 * read and nothing else. A bit the hardware raises between that read and that
 * write therefore survives, and holds the level line asserted. With
 * IRQF_ONESHOT the redelivery lands after this thread has returned -- i.e.
 * after rk_mpp_hw_power_off() -- so the line is asserted against a core whose
 * clocks are gated. The regs-live gate in rk_mpp_hw_irq() keeps that from
 * becoming MMIO, but an asserted level line nobody handles still ends in
 * "irq NN: nobody cared" and a dead encoder IRQ for the rest of the boot.
 *
 * Clearing what is actually latched, here, is the only place both facts hold:
 * the clocks are on, and the top half cannot run again until we return.
 */
static void rk_mpp_rkvenc2_drain_int_status(struct rk_mpp_hw *hw)
{
	u32 status;

	if (!rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVENC_INT_STA_BASE,
				       sizeof(u32)) ||
	    !rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVENC_INT_CLR_BASE,
				       sizeof(u32)))
		return;

	status = readl_relaxed(hw->regs[0] + RK_MPP_RKVENC_INT_STA_BASE);
	if (status)
		writel(status, hw->regs[0] + RK_MPP_RKVENC_INT_CLR_BASE);
}

static irqreturn_t rk_mpp_rkvenc2_thread(struct rk_mpp_hw *hw)
{
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_job *job;
	struct rk_mpp_cluster_recovery_result recovery;
	enum rk_mpp_activation_terminal_observation observation =
		RK_MPP_ACTIVATION_OBSERVATION_IRQ_ACCEPTED;
	struct mutex *dchs_lock = NULL;
	bool fault_pending = false;
	bool finished;
	bool quarantined;
	bool slice_ready = false;
	u32 irq_status = 0;
	int reset_ret;
	int ret;

	mutex_lock(&hw->run_lock);
	job = rk_mpp_hw_peek_irq_job(hw, &irq_status, NULL,
				     &fault_pending);
	if (!job) {
		if (fault_pending) {
			mutex_unlock(&hw->run_lock);
			return IRQ_HANDLED;
		}
		atomic_inc(&hw->srv->spurious_irq_count);
		rk_mpp_debug_record_values(hw->srv, hw,
					   RK_MPP_DEBUG_SPURIOUS_IRQ,
					   0, 0, RK_MPP_DEVICE_RKVENC,
					   -ENOENT, irq_status, 0);
		mutex_unlock(&hw->run_lock);
		return IRQ_HANDLED;
	}

	if (irq_status & (RK_MPP_RKVENC_INT_SLICE_DONE |
			  RK_MPP_RKVENC_INT_END))
		slice_ready = rk_mpp_rkvenc2_read_slice_len(hw, job, &irq_status);
	if (irq_status & RK_MPP_RKVENC_INT_BS_OVERFLOW) {
		rk_mpp_rkvenc2_handle_bs_overflow(hw, job);
		job->rkvenc_bs_overflow = true;
	}
	if (slice_ready)
		rk_mpp_session_poll_notify(job->session);

	if (!(irq_status & RK_MPP_RKVENC_INT_END)) {
		rk_mpp_hw_take_irq_status(hw, NULL);
		mutex_unlock(&hw->run_lock);
		return IRQ_HANDLED;
	}

	/*
	 * An overflow restarts the write at the bottom of the buffer, so the
	 * head of this bitstream is gone.  It usually has an interrupt of its
	 * own; report it with the one that ends the frame.
	 */
	if (job->rkvenc_bs_overflow)
		irq_status |= RK_MPP_RKVENC_INT_BS_OVERFLOW;

	job = rk_mpp_hw_take_irq_job(hw, NULL, &fault_pending, &claim);
	if (!job) {
		if (!fault_pending) {
			atomic_inc(&hw->srv->spurious_irq_count);
			rk_mpp_debug_record_values(hw->srv, hw,
						   RK_MPP_DEBUG_SPURIOUS_IRQ,
						   0, 0,
						   RK_MPP_DEVICE_RKVENC,
						   -ENOENT, irq_status, 0);
		}
		mutex_unlock(&hw->run_lock);
		return IRQ_HANDLED;
	}
	rk_mpp_debug_record_job(job, RK_MPP_DEBUG_IRQ, 0, irq_status, 0);
	rk_mpp_hw_cancel_timeout(hw);

	ret = rk_mpp_job_read_regs(job);
	if (!ret)
		ret = rk_mpp_job_store_result_word(job,
						   RK_MPP_RKVENC_INT_STA_BASE,
						   irq_status);

	dchs_lock = rk_mpp_rkvenc2_dchs_lifecycle_lock(job);
	if (rk_mpp_rkvenc2_irq_needs_reset(irq_status)) {
		reset_ret = rk_mpp_hw_stop_and_recover(hw, job, &recovery);
		if (reset_ret) {
			rk_mpp_hw_restore_or_quarantine(hw, NULL, &claim, false,
							reset_ret, reset_ret,
							&recovery, 0,
							NULL);
			rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
			mutex_unlock(&hw->run_lock);
			return IRQ_HANDLED;
		}
		if (WARN_ON_ONCE(!rk_mpp_activation_finish_terminal(hw, NULL,
								    &claim,
								       reset_ret,
								       &recovery, 0,
								       NULL))) {
			rk_mpp_hw_restore_or_quarantine(hw, NULL, &claim, false,
							-EUCLEAN, reset_ret,
							&recovery, 0,
							NULL);
			rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
			mutex_unlock(&hw->run_lock);
			return IRQ_HANDLED;
		}
	} else {
		/*
		 * Not after a reset: that cleared the status, and one that
		 * ended in terminal isolation has gated the clocks as well.
		 */
		rk_mpp_rkvenc2_drain_int_status(hw);
	}
	finished = rk_mpp_rkvenc2_irq_needs_reset(irq_status) ||
		rk_mpp_activation_finish_observed_terminal(hw, NULL, &claim,
							   observation, irq_status,
								   false, 0);
	if (WARN_ON_ONCE(!finished)) {
		quarantined =
			rk_mpp_activation_claim_quarantine(hw, NULL, &claim,
							   -EUCLEAN, 0, NULL, 0, NULL);
		WARN_ON_ONCE(!quarantined);
		rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
		mutex_unlock(&hw->run_lock);
		return IRQ_HANDLED;
	}
	rk_mpp_hw_power_off(hw);
	WARN_ON_ONCE(!rk_mpp_activation_complete_claim(job, &claim, ret));
	rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
	mutex_unlock(&hw->run_lock);

	return IRQ_HANDLED;
}

static int rk_mpp_rkvdec2_submit(
	struct rk_mpp_job *job, const struct rk_mpp_reg_image *image)
{
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_hw *hw = rk_mpp_job_get_hw(job);
	struct rk_mpp_hw *ccu = NULL;
	struct rk_mpp_hw *soft_ccu = NULL;
	enum rk_mpp_activation_terminal_observation observation =
		RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED;
	u32 start_value = 0;
	bool cleared;
	bool finished;
	bool start_seen;
	bool hard_ccu;
	bool quarantined;
	u64 generation;
	int ret;

	if (!hw)
		return READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
	if (hw->irq < 0 || !hw->regs[0]) {
		ret = -ENODEV;
		goto out_put_hw;
	}
	if (!rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVDEC_START_BASE,
				       sizeof(u32)) ||
	    !rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVDEC_INT_STA_BASE,
				       sizeof(u32))) {
		ret = -ENODEV;
		goto out_put_hw;
	}

	ret = rk_mpp_job_validate_readbacks(job, image, hw);
	if (ret)
		goto out_put_hw;
	hard_ccu = rk_mpp_rkvdec2_hard_ccu_enabled(hw);

	if (image->reg_words > RK_MPP_RKVDEC_RLC_WORD)
		rk_mpp_job_resources(job)->rkvdec_stream_addr =
			image->regs[RK_MPP_RKVDEC_RLC_WORD];

	if (hard_ccu) {
		ccu = rk_mpp_hw_get_ccu_for_core(job->session->srv, hw);
		if (!ccu) {
			ret = -ENODEV;
			goto out_put_hw;
		}
		mutex_lock(&ccu->ccu_recovery_lock);
	}

	mutex_lock(&hw->run_lock);
	if (READ_ONCE(job->current_activation->selected_hw) != hw ||
	    READ_ONCE(job->canceled)) {
		ret = READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
		goto err_unlock;
	}
	if (hard_ccu) {
		/*
		 * Keep one coordinator reference in the job and one in this
		 * submit transaction. Publish the active activation only after its
		 * coordinator association exists, so abort/fault recovery can
		 * never observe a hard job without the serialization target.
		 */
		rk_mpp_hw_get(ccu);
		rk_mpp_job_resources(job)->rkvdec_ccu = ccu;
	}
	ret = rk_mpp_hw_begin_active_job(hw, job, &generation);
	if (ret)
		goto err_unlock;

	ret = rk_mpp_hw_power_on(hw);
	if (ret)
		goto err_clear_active;
	if (!rk_mpp_hw_usable(hw) || READ_ONCE(job->canceled)) {
		ret = READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
		goto err_power_off;
	}

	if (hard_ccu) {
		if (!rk_mpp_hw_usable(hw) || READ_ONCE(job->canceled)) {
			ret = READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
			goto err_power_off;
		}
		ret = rk_mpp_rkvdec2_stage_link_table(job);
		if (ret)
			goto err_power_off;
		ret = rk_mpp_cluster_start_ccu_job(job);
		if (ret)
			goto err_power_off;
		mutex_unlock(&hw->run_lock);
		mutex_unlock(&ccu->ccu_recovery_lock);
		rk_mpp_hw_put(ccu);
		rk_mpp_hw_put(hw);
		return 0;
	}

	ret = rk_mpp_rkvdec2_acquire_soft_ccu(job);
	if (ret)
		goto err_power_off;
	soft_ccu = rk_mpp_job_resources(job)->rkvdec_ccu;

	/*
	 * BSP contract (rkvdec2_soft_ccu_enqueue): coordinator arming, core
	 * cache and task-register setup, CORE_STA, and the START doorbell
	 * form one serialized sequence — the BSP's single taskqueue worker
	 * guarantees no sibling completion or teardown re-gates an armed
	 * core mid-setup. Holding ccu->run_lock across the whole sequence
	 * is this driver's equivalent. The 2026-07-29 fix serialized only
	 * the arm and the CORE_STA/START pair; the core-side MMIO between
	 * them ran unlocked, and a sibling transition in that window
	 * re-gated the armed core and stalled the interconnect on the next
	 * write (silent mpi_dec_h265 first-submit wedge, 2026-07-30).
	 */
	if (soft_ccu) {
		mutex_lock(&soft_ccu->run_lock);
		if (!rk_mpp_hw_usable(soft_ccu) || !rk_mpp_hw_usable(hw) ||
		    READ_ONCE(job->canceled)) {
			ret = READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
			goto err_unlock_soft_ccu;
		}
		/*
		 * BSP order: register the core with the coordinator (work
		 * mode, WORK_EN, CORE_WORK) before any core-side setup, so
		 * cache and task-register writes land on a core the CCU
		 * already tracks as work-pending.
		 */
		ret = rk_mpp_cluster_arm_soft_ccu(job);
		if (ret)
			goto err_unlock_soft_ccu;
	} else if (!rk_mpp_hw_usable(hw) || READ_ONCE(job->canceled)) {
		ret = READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
		goto err_power_off;
	}
	ret = rk_mpp_rkvdec2_configure_cache(hw);
	if (ret)
		goto err_deregister_soft_ccu;
	/*
	 * Match rkvdec2_soft_ccu_enqueue(): invalidate the shared IOTLB after
	 * cache setup and before the task-register writes, CORE_STA, and START.
	 */
	if (soft_ccu && hw->iommu_domain && hw->iommu_domain->ops)
		iommu_flush_iotlb_all(hw->iommu_domain);
	ret = rk_mpp_job_write_regs(job, image, RK_MPP_RKVDEC_START_BASE,
				    &start_value, &start_seen);
	if (ret)
		goto err_deregister_soft_ccu;
	if (!start_seen) {
		ret = -EINVAL;
		goto err_deregister_soft_ccu;
	}

	ret = rk_mpp_rkvdec2_publish_and_start_core(job, generation, start_value);
	if (ret)
		goto err_deregister_soft_ccu;
	if (soft_ccu)
		mutex_unlock(&soft_ccu->run_lock);
	rk_mpp_count_started_core(job);
	mutex_unlock(&hw->run_lock);
	rk_mpp_hw_put(hw);

	return 0;

err_deregister_soft_ccu:
	/*
	 * Deregister the armed-but-unstarted core so the coordinator
	 * returns to BSP-provable idle state (the soft-path error unwind
	 * deferred from the 2026-07-29 review).
	 *
	 * CORE_IDLE is a hiword-masked pair: writing core_mask sets the bit,
	 * which force-idles the core and disconnects it from the coordinator,
	 * and writing only the write-enable half clears it again to reconnect.
	 * Both halves are required here, exactly as the reset path brackets a
	 * core it stops.  Leaving the core disconnected in a coordinator that
	 * a sibling job keeps powered would make the next job on this core
	 * program and start a clock-gated register file -- a silent AXI stall
	 * or, at best, a watchdog timeout per frame until something resets it.
	 */
	if (soft_ccu && rk_mpp_rkvdec2_soft_ccu_regs_ready(soft_ccu)) {
		writel(hw->core_mask,
		       soft_ccu->regs[0] + RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE);
		writel(hw->core_mask & RK_MPP_RKVDEC_CCU_CORE_RW_MASK,
		       soft_ccu->regs[0] + RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE);
	}
err_unlock_soft_ccu:
	if (soft_ccu)
		mutex_unlock(&soft_ccu->run_lock);
err_power_off:
	rk_mpp_hw_power_off(hw);
err_clear_active:
	cleared = rk_mpp_hw_clear_active_job(hw, job,
					     RK_MPP_TRANSITION_START_FAILURE, NULL, &claim);
	if (WARN_ON_ONCE(!cleared)) {
		rk_mpp_hw_handle_reset_failure(hw, -EUCLEAN);
		ret = 0;
		goto err_retain_active;
	}
	finished = rk_mpp_activation_finish_observed_terminal(hw, NULL, &claim,
							      observation, 0, false, 0);
	if (WARN_ON_ONCE(!finished)) {
		quarantined = rk_mpp_activation_claim_quarantine(hw, ccu, &claim,
								 -EUCLEAN, 0, NULL, 0, NULL);
		WARN_ON_ONCE(!quarantined);
		ret = 0;
		goto err_retain_active;
	}
	rk_mpp_rkvdec2_release_link_table(job);
	WARN_ON_ONCE(!rk_mpp_activation_claim_put(&claim));
	goto err_retain_active;
err_unlock:
	/*
	 * Resolve descriptor/CCU ownership before the active activation becomes
	 * externally absent. The scheduler worker that called this submit is
	 * the job's only completer, and its completion drain then finds
	 * nothing left to tear down.
	 */
	rk_mpp_rkvdec2_release_link_table(job);
err_retain_active:
	mutex_unlock(&hw->run_lock);
	if (ccu)
		mutex_unlock(&ccu->ccu_recovery_lock);
	rk_mpp_hw_put(ccu);
	rk_mpp_hw_put(hw);
	return ret;
out_put_hw:
	rk_mpp_hw_put(hw);
	return ret;
}

static int rk_mpp_rkvdec2_validate(
	struct rk_mpp_job *job, const struct rk_mpp_reg_image *image)
{
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	int ret;

	if (hw->irq < 0 || !hw->regs[0])
		return -ENODEV;
	if (!rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVDEC_START_BASE,
				       sizeof(u32)) ||
	    !rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVDEC_INT_STA_BASE,
				       sizeof(u32)))
		return -ENODEV;

	ret = rk_mpp_job_validate_readbacks(job, image, hw);
	if (ret)
		return ret;

	return rk_mpp_job_validate_write_regs(job, image,
					      RK_MPP_RKVDEC_START_BASE);
}

static irqreturn_t
rk_mpp_rkvdec2_irq(struct rk_mpp_hw *hw,
		   const struct rk_mpp_irq_register_lease *lease)
{
	const struct rk_mpp_rkvdec2_link_info *link_info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	u32 status;

	if (rk_mpp_rkvdec2_hard_ccu_enabled(hw) &&
	    rk_mpp_rkvdec2_link_regs_ready(hw, link_info) &&
	    rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVDEC_INT_STA_BASE,
				      sizeof(u32))) {
		void __iomem *link = hw->regs[RK_MPP_RKVDEC_LINK_REGION];
		u32 irq_val = readl_relaxed(link + link_info->irq_base);
		u32 core_status = readl_relaxed(hw->regs[0] +
						RK_MPP_RKVDEC_INT_STA_BASE);

		if (rk_mpp_rkvdec2_link_irq_decode(irq_val, core_status,
						   &status)) {
			atomic_inc(&hw->srv->irq_count);
			writel(rk_mpp_rkvdec2_link_irq_ack(irq_val),
			       link + link_info->irq_base);
			rk_mpp_hw_record_irq_status(hw, lease, status);

			return IRQ_WAKE_THREAD;
		}
	}

	if (!rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_RKVDEC_INT_STA_BASE,
				       sizeof(u32)))
		return IRQ_NONE;

	status = readl_relaxed(hw->regs[0] + RK_MPP_RKVDEC_INT_STA_BASE);
	if (!(status & RK_MPP_RKVDEC_IRQ_RAW))
		return IRQ_NONE;
	atomic_inc(&hw->srv->irq_count);

	writel(0, hw->regs[0] + RK_MPP_RKVDEC_INT_STA_BASE);
	rk_mpp_hw_record_irq_status(hw, lease, status);

	return IRQ_WAKE_THREAD;
}

static irqreturn_t rk_mpp_rkvdec2_hard_ccu_thread(struct rk_mpp_hw *hw)
{
	struct rk_mpp_hw *ccu;
	u32 completed = 0;
	u32 irq_status = 0;

	if (!rk_mpp_hw_take_irq_status(hw, &irq_status) || !irq_status) {
		atomic_inc(&hw->srv->spurious_irq_count);
		rk_mpp_debug_record_values(hw->srv, hw,
					   RK_MPP_DEBUG_SPURIOUS_IRQ,
					   0, 0, RK_MPP_DEVICE_RKVDEC,
					   -ESTALE, 0, 0);
		return IRQ_HANDLED;
	}

	ccu = rk_mpp_hw_get_ccu_for_core(hw->srv, hw);
	if (!ccu) {
		atomic_inc(&hw->srv->spurious_irq_count);
		rk_mpp_debug_record_values(hw->srv, hw,
					   RK_MPP_DEBUG_SPURIOUS_IRQ,
					   0, 0, RK_MPP_DEVICE_RKVDEC,
					   -ENODEV, irq_status, 0);
		return IRQ_HANDLED;
	}

	/*
	 * The CCU can finish a table on a core other than its software owner.
	 * Serialize error stop/reset and dependent aborts with admission.
	 * Every HARD-CCU owner takes recovery before a core run lock, so the
	 * drain can wait for the descriptor owner without an ABBA cycle.
	 */
	mutex_lock(&ccu->ccu_recovery_lock);
	completed = rk_mpp_rkvdec2_drain_ccu_done_jobs(ccu);
	mutex_unlock(&ccu->ccu_recovery_lock);
	if (!completed) {
		atomic_inc(&hw->srv->spurious_irq_count);
		rk_mpp_debug_record_values(hw->srv, hw,
					   RK_MPP_DEBUG_SPURIOUS_IRQ,
					   0, 0, RK_MPP_DEVICE_RKVDEC,
					   -ENOENT, irq_status, 0);
	}
	rk_mpp_hw_put(ccu);

	return IRQ_HANDLED;
}

static irqreturn_t rk_mpp_rkvdec2_thread(struct rk_mpp_hw *hw)
{
	const struct rk_mpp_rkvdec2_link_info *link_info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_job *job;
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_cluster_recovery_result recovery;
	enum rk_mpp_activation_terminal_observation observation =
		RK_MPP_ACTIVATION_OBSERVATION_IRQ_ACCEPTED;
	bool bus_idle_checked = false;
	bool fault_pending = false;
	bool finished;
	bool quarantined;
	u32 irq_status = 0;
	int bus_idle_status;
	int reset_ret;
	int ret;

	if (rk_mpp_rkvdec2_hard_ccu_enabled(hw))
		return rk_mpp_rkvdec2_hard_ccu_thread(hw);

	mutex_lock(&hw->run_lock);
	job = rk_mpp_hw_take_irq_job(hw, &irq_status, &fault_pending, &claim);
	if (!job) {
		if (fault_pending) {
			mutex_unlock(&hw->run_lock);
			return IRQ_HANDLED;
		}
		atomic_inc(&hw->srv->spurious_irq_count);
		rk_mpp_debug_record_values(hw->srv, hw,
					   RK_MPP_DEBUG_SPURIOUS_IRQ,
					   0, 0, RK_MPP_DEVICE_RKVDEC,
					   -ENOENT, irq_status, 0);
		mutex_unlock(&hw->run_lock);
		return IRQ_HANDLED;
	}
	rk_mpp_debug_record_job(job, RK_MPP_DEBUG_IRQ, 0, irq_status, 0);
	rk_mpp_hw_cancel_timeout(hw);
	ret = rk_mpp_job_read_regs(job);
	if (!ret)
		ret = rk_mpp_job_store_result_word(job,
						   RK_MPP_RKVDEC_INT_STA_BASE,
						   irq_status);
	if (!ret &&
	    job->reg_result.regions[0].reg_words > RK_MPP_RKVDEC_RLC_WORD) {
		u32 dec_get = readl_relaxed(hw->regs[0] + RK_MPP_RKVDEC_RLC_BASE);
		u32 stream_addr = rk_mpp_job_resources(job)->rkvdec_stream_addr;
		u32 dec_length;

		dec_length = rk_mpp_rkvdec2_decoded_length(dec_get, stream_addr);
		job->reg_result.regions[0].regs[RK_MPP_RKVDEC_RLC_WORD] = dec_length;
	}

	if (irq_status & link_info->err_mask) {
		reset_ret = rk_mpp_rkvdec2_reset_soft_ccu_job(job, &recovery);
		if (reset_ret) {
			rk_mpp_hw_restore_or_quarantine(hw, NULL, &claim, false,
							reset_ret, reset_ret,
							&recovery, 0,
							NULL);
			mutex_unlock(&hw->run_lock);
			return IRQ_HANDLED;
		}
		if (WARN_ON_ONCE(!rk_mpp_activation_finish_terminal(hw, NULL,
								    &claim,
								       reset_ret,
								       &recovery, 0,
								       NULL))) {
			rk_mpp_hw_restore_or_quarantine(hw, NULL, &claim, false,
							-EUCLEAN, reset_ret,
							&recovery, 0,
							NULL);
			mutex_unlock(&hw->run_lock);
			return IRQ_HANDLED;
		}
		if (!ret)
			ret = reset_ret;
	}
	bus_idle_status =
		rk_mpp_rkvdec2_wait_bus_idle(hw, &bus_idle_checked);
	finished = !!(irq_status & link_info->err_mask) ||
		rk_mpp_activation_finish_observed_terminal(hw, NULL, &claim,
							   observation, irq_status,
								   bus_idle_checked,
								   bus_idle_status);
	if (WARN_ON_ONCE(!finished)) {
		quarantined =
			rk_mpp_activation_claim_quarantine(hw, NULL, &claim,
							   -EUCLEAN, 0, NULL, 0, NULL);
		WARN_ON_ONCE(!quarantined);
		mutex_unlock(&hw->run_lock);
		return IRQ_HANDLED;
	}
	rk_mpp_hw_power_off(hw);
	WARN_ON_ONCE(!rk_mpp_activation_complete_claim(job, &claim, ret));
	mutex_unlock(&hw->run_lock);

	return IRQ_HANDLED;
}

static int rk_mpp_reg_image_word(const struct rk_mpp_job *job,
				 const struct rk_mpp_reg_image *image,
				 u32 index, const u32 **word)
{
	const struct rk_mpp_reg_layout *layout =
		rk_mpp_reg_layout_for_type(job->client_type);
	u32 absolute_offset;
	u32 region_offset;
	u32 region_index;
	int ret;

	*word = NULL;
	if (check_mul_overflow(index, (u32)sizeof(u32), &absolute_offset))
		return -EOVERFLOW;
	if (layout) {
		ret = rk_mpp_reg_region_for_span(layout, absolute_offset,
						 sizeof(u32), &region_index,
						 &region_offset);
		if (ret)
			return ret;
	} else {
		region_index = 0;
		region_offset = absolute_offset;
	}
	if (region_index >= RK_MPP_MAX_REGIONS ||
	    region_offset >= image->regions[region_index].reg_bytes)
		return 0;
	*word = &image->regions[region_index]
			.regs[region_offset / sizeof(u32)];

	return 0;
}

static int rk_mpp_av1_required_word(
	const struct rk_mpp_job *job, const struct rk_mpp_reg_image *image,
	u32 index, u32 *value)
{
	const u32 *word;
	int ret;

	if (IS_ERR_OR_NULL(image))
		return image ? PTR_ERR(image) : -EINVAL;
	ret = rk_mpp_reg_image_word(job, image, index, &word);
	if (ret)
		return ret;
	if (!word)
		return -EINVAL;

	*value = *word;
	return 0;
}

static int
rk_mpp_av1_afbc_required_span(u32 width, u32 height, u32 bits_per_pixel,
			      u64 header_size, u64 *required_span)
{
	u64 payload_block_size;
	u64 grid_header_size;
	u64 payload_size;
	u64 block_count;
	u64 pixels;

	if (!width || !height || !bits_per_pixel || !required_span)
		return -EINVAL;

	width = ALIGN(width, 16);
	height = ALIGN(height, 16);
	if (check_mul_overflow((u64)width, (u64)height, &pixels))
		return -EOVERFLOW;
	block_count = div_u64(pixels, RK_MPP_AV1_AFBC_BLOCK_PIXELS);

	/*
	 * The caller's header_size follows the BSP formula, which uses the
	 * unaligned width and (height + 28) where the payload model below uses
	 * the 16-aligned block grid. The two disagree whenever
	 * vir_top + vir_bottom exceeds 28 or the padded width is not
	 * 16-aligned, and they disagree in the unsafe direction: 3840x2160
	 * with vir_left 1 and vir_top = vir_bottom = 15 gives 525,248 against
	 * a grid header of 528,352, so the payload would be placed 3 KB inside
	 * a region the extent check believed it had covered.
	 *
	 * Which model the silicon follows is a hardware question that source
	 * reading cannot settle -- two reviewers reached opposite conclusions.
	 * Size the check by whichever is larger, which can only reject buffers
	 * a smaller estimate would have accepted, and note once when they
	 * differ so a board run says which one is right. The note is not a
	 * WARN: this runs under the validation ioctl, so userspace geometry
	 * alone reaches it. The value programmed to hardware is unaffected:
	 * this only widens the extent demanded of the imported buffer.
	 */
	grid_header_size = ALIGN(div_u64(pixels, 16),
				 RK_MPP_AV1_AFBC_HEADER_ALIGN);
	if (grid_header_size > header_size) {
		pr_info_once(KBUILD_MODNAME ": AV1 AFBC header models disagree (bsp=%llu grid=%llu for %ux%u); using the larger\n",
			     header_size, grid_header_size, width, height);
		header_size = grid_header_size;
	}
	payload_block_size =
		ALIGN((u64)bits_per_pixel * RK_MPP_AV1_AFBC_BLOCK_PIXELS / 8,
		      RK_MPP_AV1_AFBC_PAYLOAD_ALIGN);
	if (check_mul_overflow(block_count, payload_block_size,
			       &payload_size) ||
	    check_add_overflow(header_size, payload_size, required_span))
		return -EOVERFLOW;

	return 0;
}

static int
rk_mpp_av1_build_afbc_config(struct rk_mpp_job *job,
			     const struct rk_mpp_reg_image *image,
			     struct rk_mpp_av1_afbc_config *config)
{
	const struct rk_mpp_reg_binding *binding = NULL;
	dma_addr_t header_iova;
	dma_addr_t payload_iova;
	u64 header_size;
	u64 pixels;
	u64 required_span;
	u32 bits_per_pixel;
	u32 dimensions;
	u32 bit_depth;
	u32 pp_config;
	u32 padding;
	u32 output;
	u32 width;
	u32 height;
	u32 padded_width;
	u32 padded_height;
	u32 payload_offset;
	u32 stride;
	const u32 *word;
	int ret;

	memset(config, 0, sizeof(*config));
	ret = rk_mpp_reg_image_word(job, image, RK_MPP_AV1_PP_CONFIG_WORD,
				    &word);
	if (ret)
		return ret;
	if (!word)
		return 0;
	pp_config = *word;
	if ((pp_config & RK_MPP_AV1_PP_TILE_MASK) !=
	    RK_MPP_AV1_PP_TILE_16X16)
		return 0;

	ret = rk_mpp_av1_required_word(job, image,
				       RK_MPP_AV1_DIMENSIONS_WORD,
				       &dimensions);
	if (ret)
		return ret;
	ret = rk_mpp_av1_required_word(job, image,
				       RK_MPP_AV1_BIT_DEPTH_WORD,
				       &bit_depth);
	if (ret)
		return ret;
	ret = rk_mpp_av1_required_word(job, image, RK_MPP_AV1_PADDING_WORD,
				       &padding);
	if (ret)
		return ret;
	ret = rk_mpp_av1_required_word(job, image,
				       RK_MPP_AV1_AFBC_OUTPUT_WORD,
				       &output);
	if (ret)
		return ret;

	width = (dimensions >> 19) * 8;
	height = ((dimensions >> 6) & 0x1fff) * 8;
	if (!width || !height)
		return -EINVAL;
	if (check_add_overflow(width, (padding >> 20) & 0xf,
			       &padded_width) ||
	    check_add_overflow(padded_width, (padding >> 28) & 0xf,
			       &padded_width) ||
	    check_add_overflow(height, (padding >> 16) & 0xf,
			       &padded_height) ||
	    check_add_overflow(padded_height, (padding >> 24) & 0xf,
			       &padded_height))
		return -EOVERFLOW;
	if (padded_width > GENMASK(14, 0) ||
	    padded_height > GENMASK(16, 0))
		return -ERANGE;

	if ((((bit_depth >> 6) & 0x3) + 8) == 8 &&
	    (((bit_depth >> 4) & 0x3) + 8) == 8) {
		config->format = 9;
		stride = padded_width;
		bits_per_pixel = RK_MPP_AV1_AFBC_8BIT_BPP;
	} else {
		config->format = 3;
		if (check_mul_overflow(padded_width, 2U, &stride))
			return -EOVERFLOW;
		bits_per_pixel = RK_MPP_AV1_AFBC_10BIT_BPP;
	}

	if (check_add_overflow(height, 28U, &height))
		return -EOVERFLOW;
	pixels = (u64)padded_width * height;
	/* Preserve the BSP's integer division before the 64-byte alignment. */
	header_size = div_u64(pixels, 16);
	header_size = ALIGN(header_size, RK_MPP_AV1_AFBC_HEADER_ALIGN);
	if (header_size > U32_MAX)
		return -EOVERFLOW;

	for (u32 i = 0; i < image->binding_count; i++) {
		if (image->bindings[i].index == RK_MPP_AV1_AFBC_OUTPUT_WORD) {
			binding = &image->bindings[i];
			break;
		}
	}
	if (!binding || !binding->import)
		return -ERANGE;
	ret = rk_mpp_import_iova_at_offset(binding->import, binding->offset,
					   &header_iova);
	if (ret)
		return ret;
	if (output != lower_32_bits(header_iova))
		return -EINVAL;
	ret = rk_mpp_av1_afbc_required_span(padded_width, padded_height,
					    bits_per_pixel, header_size,
					    &required_span);
	if (ret)
		return ret;
	if (!binding->import->dmabuf ||
	    binding->offset > binding->import->dmabuf->size ||
	    required_span >
	    binding->import->dmabuf->size - binding->offset)
		return -ERANGE;
	if (check_add_overflow(binding->offset, (u32)header_size,
			       &payload_offset))
		return -EOVERFLOW;
	ret = rk_mpp_import_iova_at_offset(binding->import, payload_offset,
					   &payload_iova);
	if (ret)
		return ret;

	config->header_base = output;
	config->payload_base = lower_32_bits(payload_iova);
	config->input_base = output;
	config->input_stride = stride;
	config->input_size = (padded_height << 15) | padded_width;
	config->enabled = true;

	return 0;
}

static bool
rk_mpp_av1_afbc_ack_locked(struct rk_mpp_hw *hw,
			   bool *generation_observed)
{
	void __iomem *afbc = hw->regs[2];
	struct rk_mpp_service *srv = hw->srv;
	atomic64_t *observed_max_ns;
	u32 control;
	u32 status;
	u64 status_delta;
	u64 status_ns;

	lockdep_assert_held(&hw->aux_lock);
	if (generation_observed)
		*generation_observed = hw->av1_afbc_armed_generation &&
			hw->av1_afbc_status_generation ==
			hw->av1_afbc_armed_generation;
	if (!rk_mpp_hw_reg_range_valid(hw, 2,
				       RK_MPP_AV1_AFBC_ACKNOWLEDGE,
				       sizeof(u32)) ||
	    !rk_mpp_hw_reg_range_valid(hw, 2, RK_MPP_AV1_AFBC_CONTROL,
				       sizeof(u32)))
		return false;

	status = readl(afbc + RK_MPP_AV1_AFBC_ACKNOWLEDGE);
	if (!(status & BIT(0)))
		return false;

	control = readl(afbc + RK_MPP_AV1_AFBC_CONTROL);
	writel(control | BIT(0), afbc + RK_MPP_AV1_AFBC_CONTROL);
	readl(afbc + RK_MPP_AV1_AFBC_ACKNOWLEDGE);
	if (hw->av1_afbc_armed_generation && hw->av1_start_ns) {
		if (hw->av1_afbc_status_generation !=
		    hw->av1_afbc_armed_generation) {
			status_ns = ktime_get_mono_fast_ns();
			hw->av1_afbc_status_generation =
				hw->av1_afbc_armed_generation;
			hw->av1_afbc_status_ns = status_ns;
			if (srv && hw->av1_vcd_irq_ns) {
				atomic_inc(&srv->av1_afbc_after_vcd_count);
				observed_max_ns =
					&srv->av1_vcd_to_afbc_observed_max_ns;
				if (status_ns > hw->av1_vcd_irq_ns) {
					status_delta =
						status_ns - hw->av1_vcd_irq_ns;
					rk_mpp_atomic64_max(observed_max_ns,
							    status_delta);
				}
			} else if (srv) {
				atomic_inc(&srv->av1_afbc_before_vcd_count);
			}
		}
		if (generation_observed)
			*generation_observed = true;
	} else if (srv) {
		atomic_inc(&srv->av1_afbc_prestart_status_count);
	}

	return true;
}

static bool rk_mpp_av1_afbc_ack(struct rk_mpp_hw *hw)
{
	unsigned long flags;
	bool observed;

	raw_spin_lock_irqsave(&hw->aux_lock, flags);
	observed = rk_mpp_av1_afbc_ack_locked(hw, NULL);
	raw_spin_unlock_irqrestore(&hw->aux_lock, flags);

	return observed;
}

static void rk_mpp_av1_quiesce_aux_irqs(struct rk_mpp_hw *hw)
{
	void __iomem *afbc = hw->regs[2];
	struct rk_mpp_service *srv = hw->srv;
	unsigned long flags;
	bool observed;

	if (!rk_mpp_hw_reg_range_valid(hw, 2, RK_MPP_AV1_AFBC_INT_ENABLE,
				       sizeof(u32)))
		return;

	raw_spin_lock_irqsave(&hw->aux_lock, flags);
	/*
	 * Stop the level source while clocks are still available.  The read
	 * flushes the mask before the acknowledge and before the generic path
	 * publishes aux_irqs_active=false.
	 */
	writel(0, afbc + RK_MPP_AV1_AFBC_INT_ENABLE);
	readl(afbc + RK_MPP_AV1_AFBC_INT_ENABLE);
	rk_mpp_av1_afbc_ack_locked(hw, NULL);
	observed = hw->av1_afbc_armed_generation &&
		   hw->av1_afbc_status_generation ==
		   hw->av1_afbc_armed_generation;
	if (hw->av1_afbc_armed_generation) {
		if (observed)
			atomic_inc(&srv->av1_afbc_observed_at_quiesce_count);
		else
			atomic_inc(&srv->av1_afbc_not_observed_at_quiesce_count);
	}
	hw->av1_afbc_armed_generation = 0;
	raw_spin_unlock_irqrestore(&hw->aux_lock, flags);
}

static irqreturn_t rk_mpp_av1_afbc_irq(struct rk_mpp_hw *hw)
{
	bool handled;

	handled = READ_ONCE(hw->aux_irqs_active) &&
		  rk_mpp_av1_afbc_ack(hw);
	if (handled) {
		atomic_inc(&hw->srv->irq_count);
		atomic_inc(&hw->srv->av1_afbc_irq_count);
		rk_mpp_debug_record_active(hw, RK_MPP_DEBUG_IRQ, 0,
					   BIT(0), 2);
	}

	/*
	 * The line is dedicated. A VCD-thread maintenance ACK can consume the
	 * level status after GIC latches it but before this handler runs.
	 */
	return IRQ_HANDLED;
}

static int
rk_mpp_av1_program_afbc(struct rk_mpp_hw *hw,
			const struct rk_mpp_av1_afbc_config *config)
{
	void __iomem *afbc = hw->regs[2];
	unsigned long flags;
	u32 i;

	if (!config->enabled)
		return 0;
	if (!rk_mpp_hw_reg_range_valid(hw, 2,
				       RK_MPP_AV1_AFBC_COMPRESS_ENABLE +
				       sizeof(u32), sizeof(u32)))
		return -ENODEV;

	raw_spin_lock_irqsave(&hw->aux_lock, flags);
	writel_relaxed(RK_MPP_AV1_AFBC_CONTROL_STREAMS,
		       afbc + RK_MPP_AV1_AFBC_CONTROL);
	raw_spin_unlock_irqrestore(&hw->aux_lock, flags);
	for (i = 0; i < 2; i++) {
		u32 offset = i * sizeof(u32);

		writel_relaxed(config->format,
			       afbc + RK_MPP_AV1_AFBC_FORMAT + offset);
		writel_relaxed(1, afbc +
			       RK_MPP_AV1_AFBC_COMPRESS_ENABLE + offset);
		writel_relaxed(config->header_base,
			       afbc + RK_MPP_AV1_AFBC_HEADER_BASE + offset);
		writel_relaxed(config->payload_base,
			       afbc + RK_MPP_AV1_AFBC_PAYLOAD_BASE + offset);
		writel_relaxed(config->input_size,
			       afbc + RK_MPP_AV1_AFBC_INPUT_SIZE + offset);
		writel_relaxed(config->input_base,
			       afbc + RK_MPP_AV1_AFBC_INPUT_BASE + offset);
		writel_relaxed(config->input_stride,
			       afbc + RK_MPP_AV1_AFBC_INPUT_STRIDE + offset);
	}

	/* Publish every AFBC parameter before pulsing the update latch. */
	wmb();
	raw_spin_lock_irqsave(&hw->aux_lock, flags);
	writel(RK_MPP_AV1_AFBC_CONTROL_STREAMS |
	       RK_MPP_AV1_AFBC_CONTROL_UPDATE,
	       afbc + RK_MPP_AV1_AFBC_CONTROL);
	writel(RK_MPP_AV1_AFBC_CONTROL_STREAMS,
	       afbc + RK_MPP_AV1_AFBC_CONTROL);
	raw_spin_unlock_irqrestore(&hw->aux_lock, flags);

	return 0;
}

static void rk_mpp_av1_disarm_afbc(struct rk_mpp_hw *hw)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&hw->aux_lock, flags);
	hw->av1_afbc_armed_generation = 0;
	hw->av1_afbc_status_generation = 0;
	hw->av1_start_ns = 0;
	hw->av1_afbc_status_ns = 0;
	hw->av1_vcd_irq_ns = 0;
	raw_spin_unlock_irqrestore(&hw->aux_lock, flags);
}

static int rk_mpp_av1_publish_and_start(struct rk_mpp_hw *hw, u64 generation,
					bool afbc_enabled, u32 start_value)
{
	void __iomem *afbc = hw->regs[2];
	unsigned long flags;
	u32 status;
	int ret;

	lockdep_assert_held(&hw->run_lock);

	if (!afbc_enabled) {
		ret = rk_mpp_hw_publish_register_lease(hw, generation);
		if (ret)
			return ret;
		/* Publish every decoder register before the START doorbell. */
		wmb();
		writel(start_value, hw->regs[0] + RK_MPP_AV1_IRQ_BASE);
		return 0;
	}

	raw_spin_lock_irqsave(&hw->regs_lock, flags);
	raw_spin_lock(&hw->aux_lock);
	/*
	 * Keep the dedicated AFBC source masked while stale UPDATE status is
	 * drained and this generation is published.  START and unmask are in
	 * the same hard-IRQ-safe critical section: an old status cannot satisfy
	 * the new observation, and a real status cannot be cleared as
	 * pre-start.
	 */
	rk_mpp_av1_afbc_ack_locked(hw, NULL);
	ret = readl_poll_timeout_atomic(afbc + RK_MPP_AV1_AFBC_ACKNOWLEDGE,
					status, !(status & BIT(0)), 1, 100);
	if (ret) {
		raw_spin_unlock(&hw->aux_lock);
		raw_spin_unlock_irqrestore(&hw->regs_lock, flags);
		atomic_inc(&hw->srv->av1_afbc_stale_status_timeout_count);
		dev_err_ratelimited(hw->dev,
				    "AFBC status did not deassert before START: %d (status %#x)\n",
				    ret, status);
		return ret;
	}
	hw->av1_afbc_armed_generation = generation;
	hw->av1_afbc_status_generation = 0;
	hw->av1_start_ns = ktime_get_mono_fast_ns();
	WRITE_ONCE(hw->aux_irqs_active, true);
	ret = rk_mpp_hw_publish_register_lease_locked(hw, generation);
	if (ret) {
		WRITE_ONCE(hw->aux_irqs_active, false);
		hw->av1_afbc_armed_generation = 0;
		raw_spin_unlock(&hw->aux_lock);
		raw_spin_unlock_irqrestore(&hw->regs_lock, flags);
		return ret;
	}
	/* Publish all decoder/AFBC registers and the owner before START. */
	wmb();
	writel(start_value, hw->regs[0] + RK_MPP_AV1_IRQ_BASE);
	writel(1, afbc + RK_MPP_AV1_AFBC_INT_ENABLE);
	readl(afbc + RK_MPP_AV1_AFBC_INT_ENABLE);
	raw_spin_unlock(&hw->aux_lock);
	raw_spin_unlock_irqrestore(&hw->regs_lock, flags);

	return 0;
}

static int
rk_mpp_av1_activation_publish_and_start(struct rk_mpp_job *job,
					u64 generation, bool afbc_enabled,
					u32 start_value)
{
	const struct rk_mpp_reg_image *image = rk_mpp_job_sealed_image(job);
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	int ret;

	lockdep_assert_held(&hw->run_lock);
	if (IS_ERR(image))
		return PTR_ERR(image);
	rk_mpp_hw_schedule_timeout(hw);
	ret = rk_mpp_av1_publish_and_start(hw, generation, afbc_enabled,
					   start_value);
	if (ret)
		rk_mpp_hw_cancel_timeout(hw);

	return ret;
}

static void rk_mpp_av1_observe_afbc_at_vcd(struct rk_mpp_hw *hw,
					   u64 generation)
{
	struct rk_mpp_service *srv = hw->srv;
	unsigned long flags;
	bool done;

	/*
	 * ACK bit 0 is not documented as a final per-frame DMA fence and the
	 * BSP does not use it as one.  Record ordering evidence without
	 * promoting an ambiguous UPDATE/frame status into a completion proof.
	 */
	raw_spin_lock_irqsave(&hw->aux_lock, flags);
	done = hw->av1_afbc_status_generation == generation;
	raw_spin_unlock_irqrestore(&hw->aux_lock, flags);
	if (!done) {
		atomic_inc(&srv->av1_afbc_not_observed_at_vcd_count);
		return;
	}

	atomic_inc(&srv->av1_afbc_observed_at_vcd_count);
}

static void rk_mpp_av1_clear_cache(struct rk_mpp_hw *hw)
{
	static const u32 offsets[] = {
		RK_MPP_AV1_CACHE_STATUS0,
		RK_MPP_AV1_CACHE_STATUS1,
		RK_MPP_AV1_CACHE_MULTI_ID,
	};
	u32 i;

	for (i = 0; i < ARRAY_SIZE(offsets); i++) {
		if (rk_mpp_hw_reg_range_valid(hw, 1, offsets[i],
					      sizeof(u32)))
			writel_relaxed(0, hw->regs[1] + offsets[i]);
	}
}

static int rk_mpp_av1_validate(
	struct rk_mpp_job *job, const struct rk_mpp_reg_image *image)
{
	struct rk_mpp_av1_afbc_config config;
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	int ret;

	if (hw->irq < 0 || !hw->regs[0] || !hw->regs[1] || !hw->regs[2] ||
	    !hw->aux_irq_count)
		return -ENODEV;
	if (!rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_AV1_IRQ_BASE,
				       sizeof(u32)))
		return -ENODEV;

	ret = rk_mpp_job_validate_readbacks(job, image, hw);
	if (ret)
		return ret;
	ret = rk_mpp_job_validate_write_regs(job, image,
					     RK_MPP_AV1_IRQ_BASE);
	if (ret)
		return ret;

	return rk_mpp_av1_build_afbc_config(job, image, &config);
}

static int rk_mpp_av1_submit(
	struct rk_mpp_job *job, const struct rk_mpp_reg_image *image)
{
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_av1_afbc_config config;
	struct rk_mpp_hw *hw;
	struct rk_mpp_cluster_recovery_result recovery;
	u32 start_value = 0;
	bool active_owned = false;
	bool cleared;
	bool finished;
	bool iommu_reserved = false;
	bool irq_disabled;
	bool quarantined;
	bool start_failed_untrusted = false;
	bool start_seen;
	u64 generation = 0;
	int stop_ret;
	int ret;

	ret = rk_mpp_av1_build_afbc_config(job, image, &config);
	if (ret)
		return ret;
	job->av1_afbc_enabled = config.enabled;
	hw = rk_mpp_job_get_hw(job);
	if (!hw)
		return READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;

	mutex_lock(&hw->run_lock);
	if (READ_ONCE(job->current_activation->selected_hw) != hw ||
	    !rk_mpp_hw_usable(hw) || READ_ONCE(job->canceled)) {
		ret = READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
		goto err_unlock;
	}

	ret = rk_mpp_hw_power_on(hw);
	if (ret)
		goto err_unlock;
	rk_mpp_hw_deactivate_aux_irqs(hw);
	rk_mpp_av1_disarm_afbc(hw);
	if (hw->iommu_provider == RK_MPP_IOMMU_VSI) {
		ret = vsi_iommu_prepare_dma(hw->dev);
		if (ret)
			goto err_power_off;
	}
	if (!rk_mpp_hw_usable(hw) || READ_ONCE(job->canceled)) {
		ret = READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
		goto err_power_off;
	}

	ret = rk_mpp_job_write_regs(job, image, RK_MPP_AV1_IRQ_BASE,
				    &start_value, &start_seen);
	if (ret)
		goto err_power_off;
	if (!start_seen) {
		ret = -EINVAL;
		goto err_power_off;
	}
	ret = rk_mpp_av1_program_afbc(hw, &config);
	if (ret)
		goto err_power_off;
	if (hw->iommu_provider == RK_MPP_IOMMU_VSI) {
		ret = vsi_iommu_reserve_dma(hw->dev);
		if (ret)
			goto err_power_off;
		iommu_reserved = true;
	}
	if (!rk_mpp_hw_usable(hw) || READ_ONCE(job->canceled)) {
		ret = READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
		goto err_power_off;
	}
	ret = rk_mpp_hw_begin_active_job(hw, job, &generation);
	if (ret)
		goto err_power_off;
	active_owned = true;
	if (!rk_mpp_hw_usable(hw) || READ_ONCE(job->canceled)) {
		ret = READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
		goto err_power_off;
	}

	ret = rk_mpp_av1_activation_publish_and_start(job, generation,
						      config.enabled,
						      start_value);
	if (iommu_reserved) {
		vsi_iommu_release_dma(hw->dev);
		iommu_reserved = false;
	}
	if (ret) {
		start_failed_untrusted = config.enabled;
		goto err_power_off;
	}
	rk_mpp_count_started_core(job);
	mutex_unlock(&hw->run_lock);
	rk_mpp_hw_put(hw);

	return 0;

err_power_off:
	if (iommu_reserved)
		vsi_iommu_release_dma(hw->dev);
	if (active_owned)
		rk_mpp_hw_cancel_timeout(hw);
	irq_disabled = rk_mpp_hw_disable_irq_nosync(hw);
	rk_mpp_hw_synchronize_hardirq(hw);
	if (start_failed_untrusted && active_owned) {
		stop_ret = rk_mpp_hw_stop_and_recover(hw, job, &recovery);
		if (stop_ret) {
			rk_mpp_hw_handle_reset_failure(hw, stop_ret);
			/*
			 * Submission retains the failed active slot. Report acceptance
			 * so the scheduler does not complete it and drop the selected
			 * hardware while DMA quiescence remains unproved.
			 * Remove/shutdown retains and retries this ownership.
			 */
			mutex_unlock(&hw->run_lock);
			rk_mpp_hw_put(hw);
			return 0;
		}
	}
	if (active_owned) {
		cleared = rk_mpp_hw_clear_active_job(hw, job,
						     RK_MPP_TRANSITION_START_FAILURE, NULL, &claim);
		if (WARN_ON_ONCE(!cleared)) {
			rk_mpp_hw_handle_reset_failure(hw, -EUCLEAN);
			rk_mpp_hw_enable_irq(hw, irq_disabled);
			mutex_unlock(&hw->run_lock);
			rk_mpp_hw_put(hw);
			return 0;
		}
		if (start_failed_untrusted) {
			if (WARN_ON_ONCE(!rk_mpp_activation_finish_terminal(hw, NULL,
									    &claim,
									 stop_ret,
									 &recovery, 0,
									 NULL))) {
				rk_mpp_hw_restore_or_quarantine(hw, NULL, &claim, false,
								-EUCLEAN, stop_ret,
								&recovery,
								0, NULL);
				rk_mpp_hw_enable_irq(hw, irq_disabled);
				mutex_unlock(&hw->run_lock);
				rk_mpp_hw_put(hw);
				return 0;
			}
		} else {
			finished = rk_mpp_activation_finish_observed_terminal(hw, NULL,
									      &claim,
				RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED,
				0, false, 0);
			if (WARN_ON_ONCE(!finished)) {
				quarantined = rk_mpp_activation_claim_quarantine(hw, NULL,
										 &claim, -EUCLEAN,
					0, NULL, 0, NULL);
				WARN_ON_ONCE(!quarantined);
				rk_mpp_hw_enable_irq(hw, irq_disabled);
				mutex_unlock(&hw->run_lock);
				rk_mpp_hw_put(hw);
				return 0;
			}
		}
	}
	rk_mpp_hw_power_off(hw);
	if (active_owned)
		WARN_ON_ONCE(!rk_mpp_activation_claim_put(&claim));
	rk_mpp_hw_enable_irq(hw, irq_disabled);
	mutex_unlock(&hw->run_lock);
	rk_mpp_hw_put(hw);
	return ret;
err_unlock:
	mutex_unlock(&hw->run_lock);
	rk_mpp_hw_put(hw);
	return ret;
}

static irqreturn_t
rk_mpp_av1_irq(struct rk_mpp_hw *hw,
	       const struct rk_mpp_irq_register_lease *lease)
{
	unsigned long flags;
	u32 status;

	if (!rk_mpp_hw_reg_range_valid(hw, 0, RK_MPP_AV1_IRQ_BASE,
				       sizeof(u32)))
		return IRQ_NONE;

	status = readl_relaxed(hw->regs[0] + RK_MPP_AV1_IRQ_BASE);
	if (!status)
		return IRQ_NONE;
	atomic_inc(&hw->srv->irq_count);
	writel(0, hw->regs[0] + RK_MPP_AV1_IRQ_BASE);

	raw_spin_lock_irqsave(&hw->aux_lock, flags);
	hw->av1_vcd_irq_ns = ktime_get_mono_fast_ns();
	raw_spin_unlock_irqrestore(&hw->aux_lock, flags);
	rk_mpp_hw_record_irq_status(hw, lease, status);

	return IRQ_WAKE_THREAD;
}

static irqreturn_t rk_mpp_av1_thread(struct rk_mpp_hw *hw)
{
	struct rk_mpp_job *job;
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_cluster_recovery_result recovery;
	enum rk_mpp_activation_terminal_observation observation =
		RK_MPP_ACTIVATION_OBSERVATION_IRQ_ACCEPTED;
	bool fault_pending = false;
	bool finished;
	bool quarantined;
	u64 generation = 0;
	u32 irq_status = 0;
	u32 pp_config = 0;
	int reset_ret;
	int ret;

	mutex_lock(&hw->run_lock);
	job = rk_mpp_hw_peek_irq_job(hw, &irq_status,
				     &generation, &fault_pending);
	if (job && job->av1_afbc_enabled &&
	    !(irq_status & RK_MPP_AV1_ERR_MASK))
		rk_mpp_av1_observe_afbc_at_vcd(hw, generation);
	job = rk_mpp_hw_take_irq_job(hw, &irq_status, &fault_pending, &claim);
	if (!job) {
		if (fault_pending) {
			mutex_unlock(&hw->run_lock);
			return IRQ_HANDLED;
		}
		atomic_inc(&hw->srv->spurious_irq_count);
		rk_mpp_debug_record_values(hw->srv, hw,
					   RK_MPP_DEBUG_SPURIOUS_IRQ,
					   0, 0, RK_MPP_DEVICE_AV1DEC,
					   -ENOENT, irq_status, 0);
		mutex_unlock(&hw->run_lock);
		return IRQ_HANDLED;
	}
	rk_mpp_debug_record_job(job, RK_MPP_DEBUG_IRQ, 0, irq_status, 0);
	rk_mpp_hw_cancel_timeout(hw);

	rk_mpp_av1_clear_cache(hw);
	if (!rk_mpp_av1_required_word(job, rk_mpp_job_sealed_image(job),
				      RK_MPP_AV1_PP_CONFIG_WORD,
				      &pp_config) &&
	    (pp_config & RK_MPP_AV1_PP_TILE_MASK) ==
	    RK_MPP_AV1_PP_TILE_16X16)
		rk_mpp_av1_afbc_ack(hw);
	ret = rk_mpp_job_read_regs(job);
	if (!ret)
		ret = rk_mpp_job_store_result_word(job, RK_MPP_AV1_IRQ_BASE,
						   irq_status);

	if (!ret && (irq_status & RK_MPP_AV1_ERR_MASK))
		ret = -EIO;
	if (irq_status & RK_MPP_AV1_ERR_MASK) {
		reset_ret = rk_mpp_hw_stop_and_recover(hw, job, &recovery);
		if (reset_ret) {
			rk_mpp_hw_restore_or_quarantine(hw, NULL, &claim, false,
							reset_ret, reset_ret,
							&recovery, 0,
							NULL);
			mutex_unlock(&hw->run_lock);
			return IRQ_HANDLED;
		}
		if (WARN_ON_ONCE(!rk_mpp_activation_finish_terminal(hw, NULL,
								    &claim,
								       reset_ret,
								       &recovery, 0,
								       NULL))) {
			rk_mpp_hw_restore_or_quarantine(hw, NULL, &claim, false,
							-EUCLEAN, reset_ret,
							&recovery, 0,
							NULL);
			mutex_unlock(&hw->run_lock);
			return IRQ_HANDLED;
		}
		if (!ret)
			ret = reset_ret;
	}
	finished = !!(irq_status & RK_MPP_AV1_ERR_MASK) ||
		rk_mpp_activation_finish_observed_terminal(hw, NULL, &claim,
							   observation, irq_status,
								   false, 0);
	if (WARN_ON_ONCE(!finished)) {
		quarantined =
			rk_mpp_activation_claim_quarantine(hw, NULL, &claim,
							   -EUCLEAN, 0, NULL, 0, NULL);
		WARN_ON_ONCE(!quarantined);
		mutex_unlock(&hw->run_lock);
		return IRQ_HANDLED;
	}
	rk_mpp_hw_power_off(hw);
	WARN_ON_ONCE(!rk_mpp_activation_complete_claim(job, &claim, ret));
	mutex_unlock(&hw->run_lock);

	return IRQ_HANDLED;
}

static const struct rk_mpp_backend_ops rk_mpp_rkvenc2_backend_ops = {
	.validate = rk_mpp_rkvenc2_validate,
	.submit = rk_mpp_rkvenc2_submit,
	.irq = rk_mpp_rkvenc2_irq,
	.thread = rk_mpp_rkvenc2_thread,
};

static const struct rk_mpp_backend_ops rk_mpp_rkvdec2_backend_ops = {
	.validate = rk_mpp_rkvdec2_validate,
	.submit = rk_mpp_rkvdec2_submit,
	.irq = rk_mpp_rkvdec2_irq,
	.thread = rk_mpp_rkvdec2_thread,
};

static const struct rk_mpp_backend_ops rk_mpp_av1_backend_ops = {
	.validate = rk_mpp_av1_validate,
	.submit = rk_mpp_av1_submit,
	.irq = rk_mpp_av1_irq,
	.thread = rk_mpp_av1_thread,
	.quiesce_aux_irqs = rk_mpp_av1_quiesce_aux_irqs,
};

static void rk_mpp_hw_deactivate_aux_irqs(struct rk_mpp_hw *hw)
{
	u32 i;

	if (!hw->aux_irq_count)
		return;

	if (atomic_read(&hw->power_count) > 0 && hw->match->ops &&
	    hw->match->ops->quiesce_aux_irqs)
		hw->match->ops->quiesce_aux_irqs(hw);
	WRITE_ONCE(hw->aux_irqs_active, false);
	for (i = 0; i < hw->aux_irq_count; i++) {
		if (hw->aux_irqs[i].registered)
			synchronize_irq(hw->aux_irqs[i].irq);
	}
}

static irqreturn_t rk_mpp_hw_aux_irq(int irq, void *data)
{
	struct rk_mpp_aux_irq *aux = data;
	struct rk_mpp_hw *hw = aux->hw;
	struct rk_mpp_irq_register_lease lease;
	unsigned long flags;
	irqreturn_t ret;

	if (!READ_ONCE(hw->aux_irqs_active) ||
	    unlikely(READ_ONCE(hw->recovery_failed)))
		return IRQ_HANDLED;
	if (!aux->desc || !aux->desc->handler)
		return IRQ_NONE;

	raw_spin_lock_irqsave(&hw->regs_lock, flags);
	if (!rk_mpp_hw_irq_register_lease_snapshot_locked(hw, &lease)) {
		raw_spin_unlock_irqrestore(&hw->regs_lock, flags);
		return IRQ_HANDLED;
	}
	ret = aux->desc->handler(hw);
	raw_spin_unlock_irqrestore(&hw->regs_lock, flags);

	return ret;
}

static irqreturn_t rk_mpp_hw_irq(int irq, void *data)
{
	struct rk_mpp_hw *hw = data;
	struct rk_mpp_irq_register_lease lease;
	unsigned long flags;
	irqreturn_t ret;

	/* Teardown may briefly balance a quarantined IRQ before freeing it. */
	if (unlikely(READ_ONCE(hw->recovery_failed)))
		return IRQ_HANDLED;
	if (!hw->match->ops || !hw->match->ops->irq)
		return IRQ_NONE;

	/*
	 * An unpowered core cannot own the interrupt, and reading its
	 * registers with the clocks gated stalls the bus. Two paths deliver
	 * one here anyway: the threaded handler calls rk_mpp_hw_power_off()
	 * before it returns, so IRQF_ONESHOT unmasks a still-asserted line
	 * afterwards; and every recovery path disables, resets, powers off and
	 * only then re-enables, where __enable_irq()'s IRQ_RESEND replays
	 * whatever was latched while the line was lazily disabled.
	 *
	 * One gate at the dispatcher covers all three backends. Doing it per
	 * enable site would mean repeating it at each of the seven, which is
	 * how the sibling RGA driver's version of this fix came to exist in
	 * only one of the two drivers.
	 */
	raw_spin_lock_irqsave(&hw->regs_lock, flags);
	if (unlikely(!rk_mpp_hw_irq_register_lease_snapshot_locked(hw,
								   &lease))) {
		raw_spin_unlock_irqrestore(&hw->regs_lock, flags);
		return IRQ_NONE;
	}
	ret = hw->match->ops->irq(hw, &lease);
	raw_spin_unlock_irqrestore(&hw->regs_lock, flags);

	return ret;
}

static irqreturn_t rk_mpp_hw_irq_thread(int irq, void *data)
{
	struct rk_mpp_hw *hw = data;

	if (unlikely(READ_ONCE(hw->recovery_failed)))
		return IRQ_HANDLED;
	if (!hw->match->ops || !hw->match->ops->thread)
		return IRQ_HANDLED;

	return hw->match->ops->thread(hw);
}

static void
rk_mpp_session_abort_jobs(struct rk_mpp_session *session,
			  enum rk_mpp_activation_transition_reason reason)
{
	struct rk_mpp_job *job, *tmp;
	bool noted;
	LIST_HEAD(aborted);

	mutex_lock(&session->lock);
	session->state_seq++;
	list_for_each_entry_safe(job, tmp, &session->active_jobs, session_link) {
		WRITE_ONCE(job->canceled, true);
		list_move_tail(&job->session_link, &aborted);
		/*
		 * A completer fixes the result before it drains and publishes
		 * DONE.  A job caught in between is already beyond cancelling.
		 */
		if (job->state != RK_MPP_JOB_DONE &&
		    !rk_mpp_job_outcome_finalized_locked(job)) {
			noted = rk_mpp_job_note_terminal_reason_locked(job, reason, -ECANCELED);
			WARN_ON_ONCE(!noted);
		}
	}
	session->active_job_count = 0;
	mutex_unlock(&session->lock);
	rk_mpp_session_poll_notify(session);

	list_for_each_entry_safe(job, tmp, &aborted, session_link) {
		bool dispatch_retired;
		bool queue_owner;

		list_del_init(&job->session_link);
		if (job->state == RK_MPP_JOB_DONE) {
			rk_mpp_job_put(job);
			continue;
		}
		atomic_inc(&session->srv->aborted_job_count);
		queue_owner = rk_mpp_job_dequeue(job);
		dispatch_retired = rk_mpp_hw_abort_job(job, reason,
						       -ECANCELED, queue_owner);
		rk_mpp_debug_record_job(job, RK_MPP_DEBUG_ABORT, -ECANCELED,
					0, 0);
		WARN_ON_ONCE(!dispatch_retired);
		rk_mpp_job_put(job);
	}
}

static struct rk_mpp_job *
rk_mpp_session_first_job_get(struct rk_mpp_session *session)
{
	struct rk_mpp_job *job;

	mutex_lock(&session->lock);
	job = list_first_entry_or_null(&session->active_jobs,
				       struct rk_mpp_job, session_link);
	if (job)
		rk_mpp_job_get(job);
	mutex_unlock(&session->lock);

	return job;
}

static bool rk_mpp_job_is_done(struct rk_mpp_job *job)
{
	struct rk_mpp_session *session = job->session;
	bool done;

	mutex_lock(&session->lock);
	done = job->state == RK_MPP_JOB_DONE;
	mutex_unlock(&session->lock);

	return done;
}

static bool rk_mpp_job_rkvenc_slice_ready(struct rk_mpp_job *job)
{
	unsigned long flags;
	bool ready;

	spin_lock_irqsave(&job->rkvenc_slice_lock, flags);
	ready = !kfifo_is_empty(&job->rkvenc_slice_fifo);
	spin_unlock_irqrestore(&job->rkvenc_slice_lock, flags);

	return ready;
}

static bool rk_mpp_job_rkvenc_slice_done(struct rk_mpp_job *job)
{
	unsigned long flags;
	bool done;

	spin_lock_irqsave(&job->rkvenc_slice_lock, flags);
	done = job->rkvenc_slice_done;
	spin_unlock_irqrestore(&job->rkvenc_slice_lock, flags);

	return done;
}

/*
 * Returns 0 with a dequeued record, -ENODATA when the fifo is empty and the
 * last slice has already been queued (the stream is complete), or -EAGAIN when
 * more slices are still expected.  The stream-complete decision must be made
 * under the same lock as the emptiness observation: a caller that saw the fifo
 * empty and then checked rkvenc_slice_done separately would race with the IRQ
 * pushing the remaining slices in between, and conclude the stream ended while
 * undelivered records sit in the fifo.
 *
 * With @hold_last a final record at the head of the fifo is left queued and
 * reported as -EAGAIN, for a caller that may not take it yet.
 */
static int rk_mpp_job_take_rkvenc_slice(struct rk_mpp_job *job, u32 *value,
					bool hold_last)
{
	unsigned long flags;
	int ret = -EAGAIN;
	u32 head;

	spin_lock_irqsave(&job->rkvenc_slice_lock, flags);
	if (hold_last && kfifo_peek(&job->rkvenc_slice_fifo, &head) &&
	    (head & RK_MPP_RKVENC_SLICE_LAST)) {
		ret = -EAGAIN;
	} else if (kfifo_out(&job->rkvenc_slice_fifo, value, 1) == 1) {
		ret = 0;
	} else if (job->rkvenc_slice_done) {
		ret = -ENODATA;
	}
	spin_unlock_irqrestore(&job->rkvenc_slice_lock, flags);

	return ret;
}

/* Unconditional pop; only the KUnit suite still takes records this way. */
static int __maybe_unused
rk_mpp_job_pop_rkvenc_slice(struct rk_mpp_job *job, u32 *value)
{
	return rk_mpp_job_take_rkvenc_slice(job, value, false);
}

/*
 * Publish a poll-visible state change. The increment must follow the state
 * update and precede the wakeup: a poller that sampled the old sequence then
 * missed the update under session->lock is guaranteed to see the sequence
 * move rather than sleeping across the change.
 */
static void rk_mpp_session_poll_notify(struct rk_mpp_session *session)
{
	atomic64_inc(&session->poll_seq);
	wake_up_all(&session->wait);
}

static int rk_mpp_session_poll_job(struct rk_mpp_session *session, u32 flags)
{
	struct rk_mpp_job *job;
	u64 seq;
	int ret;

	for (;;) {
		seq = atomic64_read(&session->poll_seq);
		mutex_lock(&session->lock);
		job = list_first_entry_or_null(&session->active_jobs,
					       struct rk_mpp_job, session_link);
		if (!job) {
			mutex_unlock(&session->lock);
			return -EIO;
		}
		if (job->state == RK_MPP_JOB_DONE) {
			list_del_init(&job->session_link);
			if (session->active_job_count)
				session->active_job_count--;
			ret = job->result;
			mutex_unlock(&session->lock);
			if (!ret)
				ret = rk_mpp_job_copy_readback(job);
			rk_mpp_job_put(job);
			return ret;
		}
		mutex_unlock(&session->lock);

		if (flags & MPP_FLAGS_POLL_NON_BLOCK)
			return -EAGAIN;

		ret = wait_event_interruptible(session->wait,
					       atomic64_read(&session->poll_seq) !=
					       seq);
		if (ret)
			return ret;
	}
}

static int rk_mpp_poll_irq_validate_req(const struct mpp_request *req,
					struct rk_mpp_rkvenc_poll_slice_cfg *cfg,
					bool *copy_slices)
{
	int ret;

	*copy_slices = req && req->size && req->data;
	if (!*copy_slices)
		return 0;
	if (req->size < sizeof(*cfg))
		return -EINVAL;
	if (copy_from_user(cfg, req->data, sizeof(*cfg)))
		return -EFAULT;

	ret = rk_mpp_poll_irq_check_size(cfg->count_max, req->size);
	if (ret)
		return ret;

	cfg->count_ret = 0;

	return 0;
}

static int rk_mpp_poll_irq_put_slice(const struct mpp_request *req,
				     s32 count_ret, u32 value)
{
	struct rk_mpp_rkvenc_poll_slice_cfg __user *ucfg = req->data;
	u32 __user *dst = (u32 __user *)(ucfg + 1);

	if (put_user(value, dst + count_ret))
		return -EFAULT;
	if (put_user(count_ret + 1, &ucfg->count_ret))
		return -EFAULT;

	return 0;
}

/*
 * End a slice poll with the completion poll.  -EAGAIN tells the caller that
 * this call handed it nothing, so a non-blocking call that already copied
 * records out reports those instead and leaves the pending completion to the
 * next poll, like every other exit of rk_mpp_session_poll_irq().
 */
static int rk_mpp_poll_irq_finish(struct rk_mpp_session *session, u32 flags,
				  bool progressed, bool delivered)
{
	int ret = rk_mpp_session_poll_job(session, flags);

	if (ret == -EAGAIN && delivered)
		return 0;

	return rk_mpp_poll_interrupt_result(ret, progressed);
}

static int rk_mpp_session_poll_irq(struct rk_mpp_session *session,
				   const struct mpp_request *req,
				   u32 flags)
{
	struct rk_mpp_rkvenc_poll_slice_cfg cfg = {};
	bool copy_slices = false;
	bool progressed = false;
	bool req_validated = false;
	int ret;

	for (;;) {
		struct rk_mpp_job *job;
		bool done_before_pop;
		bool hold_last;
		u32 slice_info = 0;
		u64 seq;

		seq = atomic64_read(&session->poll_seq);
		job = rk_mpp_session_first_job_get(session);
		if (!job)
			return -EIO;

		if (!job->rkvenc_slice_mode) {
			rk_mpp_job_put(job);
			return rk_mpp_session_poll_job(session, flags);
		}
		if (!req_validated) {
			ret = rk_mpp_poll_irq_validate_req(req, &cfg,
							   &copy_slices);
			if (ret) {
				rk_mpp_job_put(job);
				return ret;
			}
			req_validated = true;
		}

		/*
		 * Sample completion before draining the fifo.  Every path that
		 * completes a job the poller can still reach quiesces the hard
		 * IRQ first -- the line is IRQF_ONESHOT so the handler that
		 * pushes records cannot run alongside the threaded handler that
		 * completes, and the timeout, fault and abort paths all
		 * synchronize_hardirq() before completing -- so once the job is
		 * observed done the fifo can no longer grow and a subsequent
		 * empty pop is conclusive.  (rk_mpp_session_abort_jobs() marks
		 * jobs done before draining the IRQ, but it empties
		 * session->active_jobs in the same critical section, so a
		 * poller reaches the -EIO path below rather than reaping a
		 * truncated stream.)  Sampling after the pop instead would let
		 * the IRQ push the remaining slices and complete the job inside
		 * the window, and the stale empty result would end the stream
		 * with undelivered slices still queued -- userspace never sees
		 * the last flag, keeps polling, and consumes the next job's
		 * slices as this frame's.
		 */
		done_before_pop = rk_mpp_job_is_done(job);

		/*
		 * The final record and the completion go to the caller in one
		 * call: success with bit 31 set means the job was reaped and
		 * its readback copied.  A blocking caller gets that by waiting
		 * below.  A non-blocking caller with a result buffer cannot
		 * wait, and the final record is queued before the job is
		 * marked done, so until then leave that record in the fifo
		 * rather than copy it out and fail the completion poll with
		 * -EAGAIN.  Discarding callers have no record to lose.
		 */
		hold_last = copy_slices && !done_before_pop &&
			    (flags & MPP_FLAGS_POLL_NON_BLOCK);

		ret = rk_mpp_job_take_rkvenc_slice(job, &slice_info, hold_last);
		if (!ret) {
			bool last = slice_info & RK_MPP_RKVENC_SLICE_LAST;

			progressed = true;

			if (copy_slices && cfg.count_ret < cfg.count_max) {
				ret = rk_mpp_poll_irq_put_slice(req,
							       cfg.count_ret,
							       slice_info);
				if (ret) {
					rk_mpp_job_put(job);
					return ret;
				}
				cfg.count_ret++;
			}

			rk_mpp_job_put(job);

			if (last)
				return rk_mpp_poll_irq_finish(session, flags,
							      progressed,
							      copy_slices &&
							      cfg.count_ret > 0);
			if (copy_slices && cfg.count_ret >= cfg.count_max)
				return 0;
			continue;
		}

		if (ret == -ENODATA || (ret == -EAGAIN && done_before_pop)) {
			rk_mpp_job_put(job);
			return rk_mpp_poll_irq_finish(session, flags,
						      progressed,
						      copy_slices &&
						      cfg.count_ret > 0);
		}

		rk_mpp_job_put(job);

		/*
		 * Blocking callers keep waiting with their collected records
		 * intact -- those were already written to the caller's buffer
		 * and cfg survives the sleep -- so only the non-blocking return
		 * has to carry them out.
		 */
		if (flags & MPP_FLAGS_POLL_NON_BLOCK)
			return (copy_slices && cfg.count_ret > 0) ? 0 : -EAGAIN;

		ret = wait_event_interruptible(session->wait,
					       atomic64_read(&session->poll_seq) !=
					       seq);
		if (ret)
			return rk_mpp_poll_interrupt_result(ret, progressed);
	}
}

static int rk_mpp_job_add_request(struct rk_mpp_session *session,
				  struct mpp_request *req,
				  struct rk_mpp_batch_state *batch)
{
	struct rk_mpp_job_req *job_req;
	struct rk_mpp_job *job;
	bool copy_payload;
	int ret;

	job = rk_mpp_batch_get_job(batch, session);
	if (IS_ERR(job))
		return PTR_ERR(job);

	/*
	 * These reject malformed userspace requests, so they record the same
	 * request-fail event as a materialize failure below rather than
	 * failing silently.
	 */
	if (job->req_cnt >= RK_MPP_MAX_MSG_NUM)
		ret = -EINVAL;
	else if (rk_mpp_job_check_poll_request(job, req->cmd))
		ret = -EINVAL;
	else if (req->size > RK_MPP_MAX_JOB_PAYLOAD)
		ret = -ENOMEM;
	else if (req->size && !req->data)
		ret = -EINVAL;
	else
		ret = 0;
	if (ret) {
		rk_mpp_debug_record_job(job, RK_MPP_DEBUG_REQUEST_FAIL, ret,
					0, req->cmd);
		return ret;
	}

	copy_payload = rk_mpp_cmd_copies_payload(req->cmd);
	if (req->size && !copy_payload && !access_ok(req->data, req->size)) {
		rk_mpp_debug_record_job(job, RK_MPP_DEBUG_REQUEST_FAIL, -EFAULT,
					0, req->cmd);
		return -EFAULT;
	}

	job_req = &job->reqs[job->req_cnt];
	job_req->req = *req;
	if (copy_payload && req->size) {
		job_req->payload = memdup_user(req->data, req->size);
		if (IS_ERR(job_req->payload)) {
			void *payload = job_req->payload;

			job_req->payload = NULL;
			memset(job_req, 0, sizeof(*job_req));
			rk_mpp_debug_record_job(job, RK_MPP_DEBUG_REQUEST_FAIL,
						PTR_ERR(payload), 0, req->cmd);
			return PTR_ERR(payload);
		}
	}

	ret = rk_mpp_job_materialize_request(job, job_req);
	if (ret) {
		rk_mpp_debug_record_job(job, RK_MPP_DEBUG_REQUEST_FAIL, ret,
					0, req->cmd);
		kfree(job_req->payload);
		memset(job_req, 0, sizeof(*job_req));
		return ret;
	}

	job->req_cnt++;
	job->flags |= req->flags;

	switch (req->cmd) {
	case MPP_CMD_SET_REG_WRITE:
	case MPP_CMD_SET_REG_READ:
	case MPP_CMD_SET_REG_ADDR_OFFSET:
	case MPP_CMD_SET_RCB_INFO:
		job->set_cnt++;
		break;
	case MPP_CMD_POLL_HW_FINISH:
	case MPP_CMD_POLL_HW_IRQ:
		job->poll_cnt++;
		job->poll_irq = req->cmd == MPP_CMD_POLL_HW_IRQ;
		job->poll_req = *req;
		break;
	default:
		break;
	}

	return 0;
}

static int rk_mpp_job_session_status(struct rk_mpp_job *job)
{
	struct rk_mpp_session *session = job->session;
	int ret = 0;

	if (!job->session_initialized)
		return -EINVAL;

	mutex_lock(&session->lock);
	if (job->session_seq != session->state_seq)
		ret = -ECANCELED;
	mutex_unlock(&session->lock);

	return ret;
}

/*
 * Turn one collected job into queued hardware work.  A failure is recorded
 * with the detail that tells its causes apart, and leaves the job holding no
 * core.
 */
static int rk_mpp_batch_submit_job(struct rk_mpp_job *job)
{
	struct rk_mpp_service *srv = job->session->srv;
	int ret;

	ret = rk_mpp_job_session_status(job);
	if (ret) {
		/* The epoch ties the refusal to the reset that superseded it. */
		rk_mpp_debug_record_job(job, RK_MPP_DEBUG_SUBMIT_FAIL, ret, 0,
					job->session_seq);
		goto refused;
	}

	ret = rk_mpp_job_select_hw(job);
	if (ret) {
		/*
		 * Explicit-IOVA and ordinary selection both fail with -ENODEV;
		 * the flags separate them.
		 */
		rk_mpp_debug_record_job(job, RK_MPP_DEBUG_SELECT_FAIL, ret, 0,
					job->flags);
		goto refused;
	}

	ret = rk_mpp_job_translate_reg_image(job);
	if (ret) {
		/* No register index means the whole image was refused. */
		rk_mpp_debug_record_job(job, RK_MPP_DEBUG_TRANSLATE_FAIL, ret,
					0,
					(u32)job->reg_builder.image.fail_index);
		goto release_hw;
	}
	rk_mpp_job_sync_rkvenc_inputs(job);

	ret = rk_mpp_job_submit(job);
	if (ret) {
		if (ret == -EOPNOTSUPP)
			atomic_inc(&srv->unsupported_count);
		rk_mpp_debug_record_job(job, RK_MPP_DEBUG_SUBMIT_FAIL, ret, 0,
					job->req_cnt);
		goto release_hw;
	}

	return 0;

release_hw:
	WARN_ON_ONCE(!rk_mpp_activation_release_selected_hw(job->current_activation));
refused:
	/*
	 * One count per job refused during assembly, before any hardware work.
	 * A conformance run can gate on this without parsing the event ring.
	 */
	atomic_inc(&srv->rejected_job_count);
	return ret;
}

static int rk_mpp_batch_poll_job(struct rk_mpp_job *job)
{
	int ret;

	ret = rk_mpp_job_session_status(job);
	if (!ret)
		ret = job->poll_irq ?
			rk_mpp_session_poll_irq(job->session, &job->poll_req,
						job->flags) :
			rk_mpp_session_poll_job(job->session, job->flags);
	if (ret && ret != -EAGAIN && ret != -ERESTARTSYS)
		rk_mpp_debug_record_job(job, RK_MPP_DEBUG_POLL_FAIL, ret, 0,
					job->poll_req.cmd);

	return ret;
}

/*
 * Submit every job of the batch, then collect every completion it asked for,
 * and report the first error.  One refused job does not end the batch: the
 * jobs around it may belong to other sessions, and a submitted job whose poll
 * is skipped leaves its completion at the head of its session, where the next
 * poll takes it for a later frame's.
 */
static int rk_mpp_execute_jobs(struct rk_mpp_batch_state *batch)
{
	bool progressed = batch->restart_unsafe;
	struct rk_mpp_job *job;
	int first_error = 0;
	int ret;

	list_for_each_entry(job, &batch->jobs, link) {
		if (!job->set_cnt)
			continue;
		ret = rk_mpp_batch_submit_job(job);
		if (!ret)
			progressed = true;
		else if (!first_error)
			first_error = ret;
		/* A refused job has no completion of its own to wait for. */
		if (ret)
			job->poll_cnt = 0;
	}

	list_for_each_entry(job, &batch->jobs, link) {
		if (!job->poll_cnt)
			continue;
		ret = rk_mpp_batch_poll_job(job);
		if (!ret)
			progressed = true;
		else if (!first_error)
			first_error = ret;
		if (ret == -ERESTARTSYS || ret == -EINTR)
			break;
	}

	/*
	 * -ERESTARTSYS restarts the whole ioctl, which would submit every job
	 * of this batch a second time: the frame is encoded twice into the same
	 * buffer and the duplicate is never reaped, offsetting the session's
	 * completion stream for good.  A successful poll cannot be repeated
	 * either, because it consumed its completion or slice record.  Restart
	 * only while the ioctl has had no effect.
	 */
	return rk_mpp_poll_interrupt_result(first_error, progressed);
}

static bool rk_mpp_session_initialized(struct rk_mpp_session *session)
{
	bool initialized;

	mutex_lock(&session->lock);
	initialized = session->initialized;
	mutex_unlock(&session->lock);

	return initialized;
}

/*
 * Commands that act while the batch is still being collected and do something
 * else when they run again: TRANS_FD_TO_IOVA replaces the caller's fds with
 * IOVAs, a repeated RELEASE_FD finds nothing to release, and a repeated reset
 * aborts work queued since the first one.
 */
static bool rk_mpp_cmd_restart_unsafe(u32 cmd)
{
	return cmd == MPP_CMD_TRANS_FD_TO_IOVA || cmd == MPP_CMD_RELEASE_FD ||
	       cmd == MPP_CMD_RESET_SESSION;
}

static int rk_mpp_process_request(struct rk_mpp_session *session,
				  struct mpp_request *req,
				  struct rk_mpp_batch_state *batch)
{
	u32 value;
	int ret;

	switch (req->cmd) {
	case MPP_CMD_QUERY_HW_SUPPORT:
		value = rk_mpp_get_hw_support(session->srv);
		if (put_user(value, (u32 __user *)req->data))
			return -EFAULT;
		return 0;
	case MPP_CMD_QUERY_HW_ID:
		mutex_lock(&session->lock);
		if (session->initialized) {
			value = session->client_type;
			mutex_unlock(&session->lock);
		} else {
			mutex_unlock(&session->lock);
			if (get_user(value, (u32 __user *)req->data))
				return -EFAULT;
		}
		if (value >= RK_MPP_DEVICE_BUTT ||
		    !(rk_mpp_get_hw_support(session->srv) & BIT(value)))
			return -EINVAL;
		value = rk_mpp_get_hw_id(session->srv, value);
		if (put_user(value, (u32 __user *)req->data))
			return -EFAULT;
		return 0;
	case MPP_CMD_QUERY_CMD_SUPPORT:
		if (get_user(value, (u32 __user *)req->data))
			return -EINVAL;
		value = rk_mpp_get_cmd_butt(value);
		if (put_user(value, (u32 __user *)req->data))
			return -EFAULT;
		return 0;
	case MPP_CMD_INIT_CLIENT_TYPE:
		if (get_user(value, (u32 __user *)req->data))
			return -EFAULT;
		if (value >= RK_MPP_DEVICE_BUTT ||
		    !(rk_mpp_get_hw_support(session->srv) & BIT(value)))
			return -EINVAL;
		mutex_lock(&session->lock);
		if (session->initialized && session->client_type != value) {
			mutex_unlock(&session->lock);
			return -EBUSY;
		}
		session->client_type = value;
		session->initialized = true;
		mutex_unlock(&session->lock);
		if (batch)
			batch->cur_job = NULL;
		return 0;
	case MPP_CMD_INIT_DRIVER_DATA:
		if (!rk_mpp_session_initialized(session))
			return -EINVAL;
		if (get_user(value, (u32 __user *)req->data))
			return -EFAULT;
		return 0;
	case MPP_CMD_INIT_TRANS_TABLE: {
		u16 trans_table[RK_MPP_MAX_REG_TRANS_NUM] = {};

		if (req->size > sizeof(trans_table))
			return -ENOMEM;
		if (req->size % sizeof(trans_table[0]))
			return -EINVAL;
		if (req->size && copy_from_user(trans_table, req->data, req->size))
			return -EINVAL;

		mutex_lock(&session->lock);
		memcpy(session->trans_table, trans_table,
		       sizeof(session->trans_table));
		session->trans_count = req->size / sizeof(trans_table[0]);
		mutex_unlock(&session->lock);
		if (batch)
			batch->cur_job = NULL;
		return 0;
	}
	case MPP_CMD_SET_REG_WRITE:
	case MPP_CMD_SET_REG_READ:
	case MPP_CMD_SET_REG_ADDR_OFFSET:
	case MPP_CMD_SET_RCB_INFO:
	case MPP_CMD_POLL_HW_FINISH:
	case MPP_CMD_POLL_HW_IRQ:
		return rk_mpp_job_add_request(session, req, batch);
	case MPP_CMD_RESET_SESSION:
		if (!rk_mpp_session_initialized(session))
			return -EINVAL;
		rk_mpp_batch_cancel_session_jobs(batch, session);
		rk_mpp_session_abort_jobs(session,
					  RK_MPP_TRANSITION_SESSION_RESET);
		rk_mpp_session_release_imports(session);
		return 0;
	case MPP_CMD_TRANS_FD_TO_IOVA:
		return rk_mpp_trans_fd_to_iova(session, req);
	case MPP_CMD_RELEASE_FD:
		return rk_mpp_release_fds(session, req);
	case MPP_CMD_SEND_CODEC_INFO:
		if (!rk_mpp_session_initialized(session))
			return -EINVAL;
		ret = rk_mpp_store_codec_info(session, req);
		if (!ret && batch)
			batch->cur_job = NULL;
		return ret;
	case MPP_CMD_SET_ERR_REF_HACK:
		if (!rk_mpp_session_initialized(session))
			return -EINVAL;
		return rk_mpp_copy_in_discard(req);
	default:
		return -EINVAL;
	}
}

static bool
rk_mpp_batch_server_wait_set_valid(const struct rk_mpp_msg_v1 *msg,
				   u32 msg_idx,
				   struct mpp_bat_msg __user *status_base)
{
	unsigned long expected;

	if (msg_idx % 2)
		return false;
	if (msg->cmd != MPP_CMD_SET_SESSION_FD ||
	    msg->flags != MPP_FLAGS_MULTI_MSG ||
	    msg->offset || msg->size != sizeof(struct mpp_bat_msg))
		return false;

	expected = (unsigned long)status_base;
	expected += (msg_idx / 2) * sizeof(struct mpp_bat_msg);

	return msg->data_ptr == expected;
}

static bool rk_mpp_batch_server_wait_poll_valid(const struct rk_mpp_msg_v1 *msg,
						u32 msg_idx)
{
	u32 flags = MPP_FLAGS_MULTI_MSG | MPP_FLAGS_LAST_MSG |
		    MPP_FLAGS_POLL_NON_BLOCK;

	if (!(msg_idx % 2))
		return false;

	return msg->cmd == MPP_CMD_POLL_HW_FINISH &&
	       msg->flags == flags && !msg->offset &&
	       !msg->size && !msg->data_ptr;
}

static bool
rk_mpp_is_batch_server_wait_ioctl(void __user *msg_base,
				  const struct rk_mpp_msg_v1 *first)
{
	struct mpp_bat_msg __user *status_base;
	unsigned long base = (unsigned long)msg_base;
	unsigned long data = (unsigned long)(uintptr_t)first->data_ptr;
	unsigned long span;
	u32 limit;
	u32 i;

	if (first->cmd != MPP_CMD_SET_SESSION_FD ||
	    first->flags != MPP_FLAGS_MULTI_MSG ||
	    first->offset || first->size != sizeof(struct mpp_bat_msg))
		return false;
	if (data <= base)
		return false;

	span = data - base;
	if (span % sizeof(struct rk_mpp_msg_v1))
		return false;

	limit = span / sizeof(struct rk_mpp_msg_v1);
	if (limit < 2 || limit > RK_MPP_MAX_BATCH_WAIT_MSGS || limit % 2)
		return false;

	status_base = (struct mpp_bat_msg __user *)(uintptr_t)first->data_ptr;
	for (i = 0; i < limit; i++) {
		struct rk_mpp_msg_v1 msg;

		if (i) {
			void __user *src;

			src = (u8 __user *)msg_base +
			      i * sizeof(struct rk_mpp_msg_v1);
			if (copy_from_user(&msg, src, sizeof(msg)))
				return false;
		} else {
			msg = *first;
		}

		if (i % 2) {
			if (!rk_mpp_batch_server_wait_poll_valid(&msg, i))
				return false;
		} else {
			if (!rk_mpp_batch_server_wait_set_valid(&msg, i,
								status_base))
				return false;
		}
	}

	return true;
}

static int rk_mpp_switch_session(struct rk_mpp_session **session,
				 struct fd *held_fd,
				 const struct rk_mpp_msg_v1 *msg,
				 bool *skip_group)
{
	struct mpp_bat_msg bat_msg;
	struct mpp_bat_msg __user *ubatch;
	struct fd f;
	int ret = 0;

	ubatch = (struct mpp_bat_msg __user *)(uintptr_t)msg->data_ptr;
	if (copy_from_user(&bat_msg, ubatch, sizeof(bat_msg)))
		return -EFAULT;

	*skip_group = false;

	if (bat_msg.flag & MPP_BAT_MSG_DONE) {
		*skip_group = true;
		return 0;
	}

	f = fdget(bat_msg.fd);
	if (!fd_file(f)) {
		ret = -EBADF;
		if (copy_to_user(&ubatch->ret, &ret, sizeof(ubatch->ret)))
			pr_debug("failed to write bad-fd result\n");
		*skip_group = true;
		return 0;
	}

	if (fd_file(f)->f_op != &rk_mpp_fops || !fd_file(f)->private_data) {
		fdput(f);
		return -EINVAL;
	}

	if (fd_file(*held_fd))
		fdput(*held_fd);
	*held_fd = f;
	*session = fd_file(f)->private_data;

	return 0;
}

static int rk_mpp_collect_msgs(struct rk_mpp_session *session,
			       unsigned int cmd, void __user *arg)
{
	struct rk_mpp_batch_state batch;
	struct fd held_fd = {};
	u32 msg_count = 0;
	int ret = 0;

	if (cmd != MPP_IOC_CFG_V1)
		return -EINVAL;

	memset(&batch, 0, sizeof(batch));
	INIT_LIST_HEAD(&batch.jobs);

	for (;;) {
		struct rk_mpp_msg_v1 msg;
		struct mpp_request req;
		void __user *msg_user = arg;
		bool last;

		if (msg_count >= RK_MPP_MAX_BATCH_MSGS) {
			ret = -EINVAL;
			break;
		}
		msg_count++;

		if (copy_from_user(&msg, arg, sizeof(msg))) {
			ret = -EFAULT;
			break;
		}
		arg += sizeof(msg);

		if (rk_mpp_check_cmd_v1(msg.cmd)) {
			ret = -EFAULT;
			break;
		}
		ret = rk_mpp_check_msg_flags(msg.cmd, msg.flags);
		if (ret)
			break;

		last = !(msg.flags & MPP_FLAGS_MULTI_MSG) ||
		       (msg.flags & MPP_FLAGS_LAST_MSG);

		if (msg.cmd == MPP_CMD_SET_SESSION_FD) {
			if (rk_mpp_is_batch_server_wait_ioctl(msg_user, &msg)) {
				ret = -EOPNOTSUPP;
				break;
			}
			ret = rk_mpp_switch_session(&session, &held_fd, &msg,
						    &batch.skip_group);
			batch.cur_job = NULL;
			if (ret)
				break;
			if (last)
				break;
			continue;
		}

		if (batch.skip_group) {
			if (last)
				break;
			continue;
		}

		if (batch.req_cnt >= RK_MPP_MAX_BATCH_REQS) {
			ret = -EINVAL;
			break;
		}
		batch.req_cnt++;

		rk_mpp_msg_v1_to_request(&msg, &req);

		ret = rk_mpp_process_request(session, &req, &batch);
		if (ret)
			break;
		if (rk_mpp_cmd_restart_unsafe(req.cmd))
			batch.restart_unsafe = true;
		if (last)
			break;
	}

	if (!ret)
		ret = rk_mpp_execute_jobs(&batch);

	rk_mpp_batch_release_jobs(&batch);

	if (fd_file(held_fd))
		fdput(held_fd);

	return ret;
}

static long rk_mpp_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct rk_mpp_session *session = filp->private_data;

	if (!session)
		return -EINVAL;

	atomic_inc(&session->srv->ioctl_count);

	return rk_mpp_collect_msgs(session, cmd, (void __user *)arg);
}

static int rk_mpp_open(struct inode *inode, struct file *filp)
{
	struct rk_mpp_session *session;

	session = kzalloc(sizeof(*session), GFP_KERNEL);
	if (!session)
		return -ENOMEM;

	session->srv = &rk_mpp_srv;
	session->id = (u32)atomic_inc_return(&rk_mpp_srv.next_session_id);
	session->client_type = RK_MPP_DEVICE_BUTT;
	mutex_init(&session->lock);
	mutex_init(&session->explicit_map_lock);
	init_waitqueue_head(&session->wait);
	atomic64_set(&session->poll_seq, 0);
	refcount_set(&session->refs, 1);
	INIT_LIST_HEAD(&session->imports);
	INIT_LIST_HEAD(&session->active_jobs);
	filp->private_data = session;

	return nonseekable_open(inode, filp);
}

static int rk_mpp_release(struct inode *inode, struct file *filp)
{
	struct rk_mpp_session *session = filp->private_data;

	if (!session)
		return 0;

	rk_mpp_session_abort_jobs(session, RK_MPP_TRANSITION_SESSION_CLOSE);
	rk_mpp_session_release_imports(session);
	rk_mpp_session_put(session);
	filp->private_data = NULL;

	return 0;
}

static const struct file_operations rk_mpp_fops = {
	.owner		= THIS_MODULE,
	.open		= rk_mpp_open,
	.release	= rk_mpp_release,
	.unlocked_ioctl	= rk_mpp_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= rk_mpp_ioctl,
#endif
	.llseek		= noop_llseek,
};

static int rk_mpp_debug_events_show(struct seq_file *s, void *unused)
{
	struct rk_mpp_service *srv = s->private;
	struct rk_mpp_debug_event *events;
	unsigned long flags;
	u32 count;
	u32 first;
	u32 i;

	events = kcalloc(RK_MPP_DEBUG_EVENT_COUNT, sizeof(*events), GFP_KERNEL);
	if (!events)
		return -ENOMEM;

	raw_spin_lock_irqsave(&srv->debug_lock, flags);
	count = srv->debug_event_count;
	first = (srv->debug_event_head + RK_MPP_DEBUG_EVENT_COUNT - count) %
		RK_MPP_DEBUG_EVENT_COUNT;
	for (i = 0; i < count; i++)
		events[i] = srv->debug_events[(first + i) %
					      RK_MPP_DEBUG_EVENT_COUNT];
	raw_spin_unlock_irqrestore(&srv->debug_lock, flags);

	seq_puts(s, "# seq timestamp_ns event device hw core session job client result irq data\n");
	for (i = 0; i < count; i++) {
		struct rk_mpp_debug_event *event = &events[i];

		seq_printf(s, "%llu %llu %s %s %s %d %u %u %u %d %#x %#llx\n",
			   event->seq, event->timestamp_ns,
			   rk_mpp_debug_event_name(event->type),
			   event->dev_name, event->hw_name, event->core_id,
			   event->session_id, event->job_id,
			   event->client_type, event->result,
			   event->irq_status, event->data);
	}

	kfree(events);
	return 0;
}

static int rk_mpp_debug_events_open(struct inode *inode, struct file *file)
{
	return single_open(file, rk_mpp_debug_events_show, inode->i_private);
}

static ssize_t rk_mpp_debug_events_clear(struct file *file,
					 const char __user *buf, size_t len,
					 loff_t *ppos)
{
	struct seq_file *seq = file->private_data;
	struct rk_mpp_service *srv = seq->private;
	unsigned long flags;
	bool clear;
	int ret;

	ret = kstrtobool_from_user(buf, len, &clear);
	if (ret)
		return ret;
	if (!clear)
		return -EINVAL;

	raw_spin_lock_irqsave(&srv->debug_lock, flags);
	srv->debug_event_head = 0;
	srv->debug_event_count = 0;
	raw_spin_unlock_irqrestore(&srv->debug_lock, flags);

	return len;
}

static const struct file_operations rk_mpp_debug_events_fops = {
	.owner = THIS_MODULE,
	.open = rk_mpp_debug_events_open,
	.read = seq_read,
	.write = rk_mpp_debug_events_clear,
	.llseek = seq_lseek,
	.release = single_release,
};

static int rk_mpp_debug_state_show(struct seq_file *s, void *unused)
{
	struct rk_mpp_service *srv = s->private;
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *job;
	struct {
		u64 val;
		u32 session_id;
		u32 job_id;
		bool active;
	} dchs[RK_MPP_RKVENC_MAX_DCHS_CORES] = {};
	unsigned long flags;
	u64 next_event_seq;
	u64 snapshot_ns = ktime_get_mono_fast_ns();
	u32 recent_events;
	u32 i;

	raw_spin_lock_irqsave(&srv->debug_lock, flags);
	recent_events = srv->debug_event_count;
	next_event_seq = srv->debug_event_next_seq;
	raw_spin_unlock_irqrestore(&srv->debug_lock, flags);

	seq_printf(s, "version=%s hw_support=%#x bound_hw=%u trace_mask=%#x\n",
		   RK_MPP_REWRITE_VERSION, READ_ONCE(srv->hw_support),
		   READ_ONCE(srv->bound_hw_count),
		   READ_ONCE(srv->debug_trace_mask));
	seq_printf(s, "jobs submitted=%d queued=%d scheduled=%d dispatched=%d started=%d completed=%d failed=%d aborted=%d\n",
		   atomic_read(&srv->submitted_job_count),
		   atomic_read(&srv->queued_job_count),
		   atomic_read(&srv->scheduled_job_count),
		   atomic_read(&srv->dispatched_job_count),
		   atomic_read(&srv->started_job_count),
		   atomic_read(&srv->completed_job_count),
		   atomic_read(&srv->failed_job_count),
		   atomic_read(&srv->aborted_job_count));
	seq_printf(s, "errors unsupported=%d rejected=%d timeout=%d reset=%d recovery_failure=%d reset_deassert_contended=%d reset_deassert=%d iommu_fault=%d iommu_refresh=%d iommu_idle_fault=%d irq=%d spurious_irq=%d rkvdec_bus_not_idle=%d av1_afbc_irq=%d av1_afbc_prestart_status=%d av1_afbc_stale_status_timeout=%d av1_afbc_before_vcd=%d av1_afbc_after_vcd=%d av1_afbc_observed_at_vcd=%d av1_afbc_not_observed_at_vcd=%d av1_afbc_observed_at_quiesce=%d av1_afbc_not_observed_at_quiesce=%d av1_reset_idle_unproven=%d av1_vcd_to_afbc_observed_max_ns=%lld\n",
		   atomic_read(&srv->unsupported_count),
		   atomic_read(&srv->rejected_job_count),
		   atomic_read(&srv->timeout_count),
		   atomic_read(&srv->reset_count),
		   atomic_read(&srv->recovery_failure_count),
		   atomic_read(&srv->reset_deassert_contended_count),
		   atomic_read(&srv->reset_deassert_count),
		   atomic_read(&srv->iommu_fault_count),
		   atomic_read(&srv->iommu_refresh_count),
		   atomic_read(&srv->iommu_idle_fault_count),
		   atomic_read(&srv->irq_count),
		   atomic_read(&srv->spurious_irq_count),
		   atomic_read(&srv->rkvdec_bus_not_idle_count),
		   atomic_read(&srv->av1_afbc_irq_count),
		   atomic_read(&srv->av1_afbc_prestart_status_count),
		   atomic_read(&srv->av1_afbc_stale_status_timeout_count),
		   atomic_read(&srv->av1_afbc_before_vcd_count),
		   atomic_read(&srv->av1_afbc_after_vcd_count),
		   atomic_read(&srv->av1_afbc_observed_at_vcd_count),
		   atomic_read(&srv->av1_afbc_not_observed_at_vcd_count),
		   atomic_read(&srv->av1_afbc_observed_at_quiesce_count),
		   atomic_read(&srv->av1_afbc_not_observed_at_quiesce_count),
		   atomic_read(&srv->av1_reset_idle_unproven_count),
		   atomic64_read(&srv->av1_vcd_to_afbc_observed_max_ns));
	seq_printf(s, "io ioctl=%d imports=%d recent_events=%u next_event_seq=%llu\n",
		   atomic_read(&srv->ioctl_count), atomic_read(&srv->import_count),
		   recent_events, next_event_seq);

	seq_puts(s, "\n# hardware: device hw core online recovery_failed pm_active refs queued irq active_session active_job active_client active_ms ccu_mode\n");
	if (!mutex_trylock(&srv->hw_lock))
		return -EBUSY;
	list_for_each_entry(hw, &srv->hw_list, link) {
		u32 active_session = 0;
		u32 active_job = 0;
		u32 active_client = RK_MPP_DEVICE_BUTT;
		u32 irq_status;
		u64 active_start_ns = 0;
		u64 active_ms;
		const char *ccu_mode = "none";

		spin_lock_irqsave(&hw->lock, flags);
		job = rk_mpp_hw_active_job_locked(hw);
		if (job) {
			active_session = job->session->id;
			active_job = job->id;
			active_client = job->client_type;
			active_start_ns = rk_mpp_job_resources(job)->hw_start_ns;
		}
		irq_status = hw->irq_status;
		spin_unlock_irqrestore(&hw->lock, flags);
		active_ms = active_start_ns && snapshot_ns >= active_start_ns ?
			(snapshot_ns - active_start_ns) / NSEC_PER_MSEC : 0;

		if (rk_mpp_rkvdec2_soft_ccu_enabled(hw))
			ccu_mode = "soft";
		else if (rk_mpp_rkvdec2_hard_ccu_enabled(hw))
			ccu_mode = "hard";

		seq_printf(s, "%s %s %d %u %u %u %d %d %#x %u %u %u %llu %s\n",
			   dev_name(hw->dev), hw->match->name, hw->core_id,
			   READ_ONCE(hw->online),
			   READ_ONCE(hw->recovery_failed),
			   pm_runtime_active(hw->dev),
			   refcount_read(&hw->refs),
			   atomic_read(&hw->queued_job_count), irq_status,
			   active_session, active_job, active_client, active_ms,
			   ccu_mode);
	}

	seq_puts(s, "\n# clusters: node coordinator members cores core_type reset_domain dma_groups\n");
	for (i = 0; i < srv->cluster_count; i++) {
		struct rk_mpp_cluster *cluster = &srv->clusters[i];
		const char *coordinator = cluster->coordinator ?
			dev_name(cluster->coordinator->dev) : "-";

		seq_printf(s, "%pOF %s %u %u %u %u %u\n", cluster->node,
			   coordinator, cluster->member_count,
			   cluster->core_count, cluster->member_type,
			   !!cluster->reset_domain,
			   rk_mpp_cluster_dma_group_count_locked(cluster));
	}
	mutex_unlock(&srv->hw_lock);

	seq_puts(s, "\n# queue: device core session job client requests registers flags canceled queued_ms\n");
	if (!mutex_trylock(&srv->sched_lock))
		return -EBUSY;
	list_for_each_entry(job, &srv->queued_jobs, sched_link) {
		u64 queued_ms = job->queued_ns && snapshot_ns >= job->queued_ns ?
			(snapshot_ns - job->queued_ns) / NSEC_PER_MSEC : 0;

		seq_printf(s, "%s %d %u %u %u %u %u %#x %u %llu\n",
			   dev_name(job->current_activation->selected_hw->dev),
			   job->current_activation->selected_hw->core_id,
			   job->session->id, job->id,
			   job->client_type, job->req_cnt,
			   job->reg_builder.image.reg_words, job->flags,
			   READ_ONCE(job->canceled), queued_ms);
	}
	mutex_unlock(&srv->sched_lock);

	spin_lock_irqsave(&srv->rkvenc_dchs_lock, flags);
	for (i = 0; i < RK_MPP_RKVENC_MAX_DCHS_CORES; i++) {
		job = srv->rkvenc_dchs[i].job;
		dchs[i].active = !!job;
		dchs[i].val = srv->rkvenc_dchs[i].val;
		if (job) {
			dchs[i].session_id = job->session->id;
			dchs[i].job_id = job->id;
		}
	}
	spin_unlock_irqrestore(&srv->rkvenc_dchs_lock, flags);

	seq_puts(s, "\n# dchs: core active session job value\n");
	for (i = 0; i < RK_MPP_RKVENC_MAX_DCHS_CORES; i++)
		seq_printf(s, "%u %u %u %u %#llx\n", i, dchs[i].active,
			   dchs[i].session_id, dchs[i].job_id, dchs[i].val);

	return 0;
}

static int rk_mpp_debug_state_open(struct inode *inode, struct file *file)
{
	return single_open(file, rk_mpp_debug_state_show, inode->i_private);
}

static const struct file_operations rk_mpp_debug_state_fops = {
	.owner = THIS_MODULE,
	.open = rk_mpp_debug_state_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static void
rk_mpp_debugfs_create_core_counts(const char *prefix,
				  atomic_t counters[RK_MPP_DEBUG_CLIENT_COUNT]
						   [RK_MPP_CORE_COUNTER_COUNT])
{
	static const char * const names[RK_MPP_DEBUG_CLIENT_COUNT] = {
		[RK_MPP_DEBUG_CLIENT_AV1] = "av1dec",
		[RK_MPP_DEBUG_CLIENT_RKVDEC] = "rkvdec",
		[RK_MPP_DEBUG_CLIENT_RKVENC] = "rkvenc",
	};
	char name[48];
	u32 client;

	for (client = 0; client < RK_MPP_DEBUG_CLIENT_COUNT; client++) {
		for (u32 i = 0; i < RK_MPP_CORE_COUNTER_COUNT; i++) {
			snprintf(name, sizeof(name), "%s_%s_core%u_count",
				 prefix, names[client], i);
			debugfs_create_atomic_t(name, 0444,
						rk_mpp_srv.debugfs_root,
						&counters[client][i]);
		}
	}
}

static void
rk_mpp_debugfs_create_core_times(const char *prefix,
				 atomic64_t counters[RK_MPP_DEBUG_CLIENT_COUNT]
						    [RK_MPP_CORE_COUNTER_COUNT])
{
	static const char * const names[RK_MPP_DEBUG_CLIENT_COUNT] = {
		[RK_MPP_DEBUG_CLIENT_AV1] = "av1dec",
		[RK_MPP_DEBUG_CLIENT_RKVDEC] = "rkvdec",
		[RK_MPP_DEBUG_CLIENT_RKVENC] = "rkvenc",
	};
	char name[48];
	u32 client;

	for (client = 0; client < RK_MPP_DEBUG_CLIENT_COUNT; client++) {
		for (u32 i = 0; i < RK_MPP_CORE_COUNTER_COUNT; i++) {
			snprintf(name, sizeof(name), "%s_%s_core%u",
				 prefix, names[client], i);
			rk_mpp_debugfs_create_atomic64(name,
						       &counters[client][i]);
		}
	}
}

static void rk_mpp_hw_pm_disable(void *data)
{
	struct device *dev = data;
	int ret;

	pm_runtime_dont_use_autosuspend(dev);
	if (pm_runtime_enabled(dev)) {
		pm_runtime_barrier(dev);
		ret = pm_runtime_suspend(dev);
		if (ret < 0)
			dev_warn(dev,
				 "failed to suspend before disabling runtime PM: %d\n",
				 ret);
	}
	pm_runtime_disable(dev);
}

static void rk_mpp_of_node_put(void *data)
{
	of_node_put(data);
}

static int rk_mpp_hw_read_rcb_info(struct rk_mpp_hw *hw)
{
	u32 vals[RK_MPP_MAX_RCB_ELEMS * 2];
	struct device *dev = hw->dev;
	int count;
	int ret;
	u32 i;

	count = device_property_count_u32(dev, "rockchip,rcb-info");
	if (count <= 0)
		return 0;
	if (count % 2 || count > (int)ARRAY_SIZE(vals)) {
		dev_warn(dev, "ignoring invalid rockchip,rcb-info count %d\n",
			 count);
		return 0;
	}

	ret = device_property_read_u32_array(dev, "rockchip,rcb-info",
					     vals, count);
	if (ret)
		return ret;

	hw->rcb_count = count / 2;
	for (i = 0; i < hw->rcb_count; i++) {
		hw->rcb_descs[i].index = vals[i * 2];
		hw->rcb_descs[i].size = vals[i * 2 + 1];
	}

	return 0;
}

static int rk_mpp_hw_alloc_rcb(struct rk_mpp_hw *hw)
{
	struct device *dev = hw->dev;
	u32 vals[2];
	size_t size;
	int ret;

	if (!hw->match->contributes_support)
		return 0;

	ret = device_property_read_u32_array(dev, "rockchip,rcb-iova",
					     vals, ARRAY_SIZE(vals));
	if (ret)
		return 0;

	size = PAGE_ALIGN(vals[1]);
	if (!size)
		return 0;

	hw->rcb_vaddr = dmam_alloc_coherent(dev, size, &hw->rcb_iova,
					    GFP_KERNEL);
	if (!hw->rcb_vaddr)
		return -ENOMEM;
	ret = rk_mpp_dma_u32_span(hw->rcb_iova, size);
	if (ret) {
		dev_err(dev, "reject RCB DMA span %pad size %zu: %d\n",
			&hw->rcb_iova, size, ret);
		return ret;
	}
	hw->rcb_size = size;

	of_property_read_u32(dev->of_node, "rockchip,rcb-min-width",
			     &hw->rcb_min_width);
	ret = rk_mpp_hw_read_rcb_info(hw);
	if (ret)
		return ret;

	dev_info(dev, "rcb scratch dma %pad size %zu min_width %u descs %u\n",
		 &hw->rcb_iova, hw->rcb_size, hw->rcb_min_width,
		 hw->rcb_count);

	return 0;
}

static void rk_mpp_hw_read_rkvdec_ccu_mode(struct rk_mpp_hw *hw)
{
	struct device *dev = hw->dev;
	u32 mode = RK_MPP_RKVDEC_CCU_MODE_SOFT;
	u32 requested;

	if (hw->match->type != RK_MPP_DEVICE_RKVDEC || !hw->ccu_node)
		return;

	requested = mode;
	if (of_property_read_u32(hw->ccu_node, "rockchip,ccu-mode", &requested))
		requested = mode;

	mode = rk_mpp_rkvdec2_normalize_ccu_mode(requested);
	if (mode != requested)
		dev_warn(dev, "invalid rkvdec ccu-mode %u; using soft mode\n",
			 requested);
	hw->rkvdec_ccu_mode = mode;
}

static int rk_mpp_hw_alloc_rkvdec_link(struct rk_mpp_hw *hw)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct device *dev = hw->dev;
	u32 capacity;
	size_t node_size;
	size_t size;
	int ret;

	if (hw->match->type != RK_MPP_DEVICE_RKVDEC ||
	    !rk_mpp_rkvdec2_hard_ccu_enabled(hw))
		return 0;

	if (!rk_mpp_rkvdec2_link_regs_ready(hw, info)) {
		dev_err(dev, "rkvdec link MMIO unavailable in hard-CCU mode\n");
		return -EOPNOTSUPP;
	}

	capacity = hw->task_capacity;
	if (capacity < 2)
		return dev_err_probe(dev, -EINVAL,
				     "hard-CCU link pool needs at least two nodes\n");
	node_size = rk_mpp_rkvdec2_link_node_size(info);
	if (check_mul_overflow((size_t)capacity, node_size, &size))
		return -EOVERFLOW;

	hw->rkvdec_link_vaddr = dmam_alloc_coherent(dev, size,
						    &hw->rkvdec_link_iova,
						    GFP_KERNEL);
	if (!hw->rkvdec_link_vaddr)
		return -ENOMEM;
	ret = rk_mpp_dma_u32_span(hw->rkvdec_link_iova, size);
	if (ret) {
		dev_err(dev, "reject RKVDEC link DMA span %pad size %zu: %d\n",
			&hw->rkvdec_link_iova, size, ret);
		return ret;
	}
	hw->rkvdec_link_used = devm_bitmap_zalloc(dev, capacity, GFP_KERNEL);
	if (!hw->rkvdec_link_used)
		return -ENOMEM;

	hw->rkvdec_link_node_size = node_size;
	hw->rkvdec_link_capacity = capacity;

	dev_info(dev, "rkvdec link table dma %pad nodes %u node_size %zu\n",
		 &hw->rkvdec_link_iova, hw->rkvdec_link_capacity,
		 node_size);

	return 0;
}

static int rk_mpp_hw_read_id(struct rk_mpp_hw *hw)
{
	int ret;

	if (!hw->match->contributes_support || !hw->regs[0])
		return 0;

	ret = rk_mpp_hw_power_on(hw);
	if (ret)
		return ret;

	hw->hw_id = readl(hw->regs[0]);
	rk_mpp_hw_power_off(hw);
	ret = rk_mpp_validate_hw_id(true, hw->match->expected_hw_id,
				    hw->hw_id);
	if (ret)
		return dev_err_probe(hw->dev, ret,
				     "%s hardware id %#x does not match expected %#x\n",
				     hw->match->name, hw->hw_id,
				     hw->match->expected_hw_id);

	return 0;
}

static int rk_mpp_hw_probe(struct platform_device *pdev)
{
	const struct rk_mpp_hw_match *match;
	struct rk_mpp_hw *hw;
	struct device *dev = &pdev->dev;
	int alias_id;
	bool hard_ccu_dma_ready;
	int ret;
	int i;

	match = of_device_get_match_data(dev);
	if (!match)
		return -ENODEV;

	hw = devm_kzalloc(dev, sizeof(*hw), GFP_KERNEL);
	if (!hw)
		return -ENOMEM;

	hw->dev = dev;
	hw->srv = &rk_mpp_srv;
	hw->match = match;
	hw->genpd_attached = !IS_ERR_OR_NULL(dev->pm_domain) &&
			     of_property_present(dev->of_node,
						 "power-domains");
	hw->irq = -1;
	hw->taskqueue_node = U32_MAX;
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;
	rk_mpp_hw_state_init(hw, match->type == RK_MPP_DEVICE_BUTT);

	hw->ccu_node = of_parse_phandle(dev->of_node, "rockchip,ccu", 0);
	if (hw->ccu_node) {
		ret = devm_add_action_or_reset(dev, rk_mpp_of_node_put,
					       hw->ccu_node);
		if (ret)
			return ret;
	}

	of_property_read_u32(dev->of_node, "rockchip,taskqueue-node",
			     &hw->taskqueue_node);
	of_property_read_u32(dev->of_node, "rockchip,task-capacity",
			     &hw->task_capacity);
	of_property_read_u32(dev->of_node, "rockchip,core-mask",
			     &hw->core_mask);
	ret = rk_mpp_validate_core_topology(!!match->ccu_compatible,
					    !!hw->ccu_node,
					    match->requires_core_mask,
					    hw->core_mask);
	if (ret)
		return dev_err_probe(dev, ret,
				     "%s has no required %s\n", match->name,
				     !hw->ccu_node ? "CCU" : "core mask");
	if (match->ccu_compatible &&
	    !of_device_is_compatible(hw->ccu_node, match->ccu_compatible))
		return dev_err_probe(dev, -EINVAL,
				     "%s references an incompatible CCU\n",
				     match->name);
	if (match->ccu_compatible && !of_device_is_available(hw->ccu_node))
		return dev_err_probe(dev, -ENODEV,
				     "%s references a disabled CCU\n",
				     match->name);
	rk_mpp_hw_read_rkvdec_ccu_mode(hw);
	hw->iommu_node = of_parse_phandle(dev->of_node, "iommus", 0);
	if (hw->iommu_node) {
		ret = devm_add_action_or_reset(dev, rk_mpp_of_node_put,
					       hw->iommu_node);
		if (ret)
			return ret;
	}

	for (i = 0; i < RK_MPP_MAX_HW_REGS; i++) {
		struct resource *res;

		res = platform_get_resource(pdev, IORESOURCE_MEM, i);
		if (!res)
			break;

		hw->regs[i] = devm_ioremap_resource(dev, res);
		if (IS_ERR(hw->regs[i]))
			return PTR_ERR(hw->regs[i]);

		hw->reg_size[i] = resource_size(res);
		hw->num_regs++;
	}
	if (match->reg_layout)
		ret = rk_mpp_validate_mmio_layout(match->reg_layout,
						  hw->num_regs,
						  hw->reg_size);
	else
		ret = rk_mpp_validate_mmio_size(match->min_reg_size,
						hw->num_regs,
						hw->reg_size[0]);
	if (ret)
		return dev_err_probe(dev, ret,
				     "%s register window is missing or too small\n",
				     match->name);

	ret = platform_get_irq_optional(pdev, 0);
	if (ret < 0 && ret != -ENXIO)
		return ret;
	if (ret >= 0)
		hw->irq = ret;

	ret = rk_mpp_validate_clock_count(match->requires_clocks,
					  devm_clk_bulk_get_all(dev, &hw->clks));
	if (ret < 0)
		return ret;
	hw->num_clks = ret;

	ret = rk_mpp_hw_read_clk_rates(hw);
	if (ret)
		return ret;

	hw->resets = devm_reset_control_array_get_optional_exclusive(dev);
	if (IS_ERR(hw->resets))
		return PTR_ERR(hw->resets);

	/*
	 * Reset controls and the immutable topology identity are now complete.
	 * Publish domain membership before runtime PM or read-ID can deassert.
	 */
	ret = rk_mpp_hw_init_reset_domain(hw);
	if (ret)
		return dev_err_probe(dev, ret,
				     "cannot register reset-domain authority\n");

	ret = rk_mpp_hw_alloc_rcb(hw);
	if (ret)
		return ret;

	ret = rk_mpp_hw_alloc_rkvdec_link(hw);
	if (ret)
		return ret;

	pm_runtime_set_autosuspend_delay(dev, 200);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_enable(dev);
	ret = devm_add_action_or_reset(dev, rk_mpp_hw_pm_disable, dev);
	if (ret)
		return ret;

	ret = rk_mpp_hw_read_id(hw);
	if (ret)
		return ret;

	if (match->ops && match->ops->irq) {
		if (hw->irq < 0)
			return -ENODEV;
		ret = devm_request_threaded_irq(dev, hw->irq, rk_mpp_hw_irq,
						rk_mpp_hw_irq_thread,
						IRQF_ONESHOT, dev_name(dev), hw);
		if (ret)
			return ret;
		hw->irq_registered = true;
	}

	if (match->aux_irq_count > RK_MPP_MAX_AUX_IRQS)
		return -E2BIG;
	hw->aux_irq_count = match->aux_irq_count;
	for (i = 0; i < hw->aux_irq_count; i++) {
		struct rk_mpp_aux_irq *aux = &hw->aux_irqs[i];
		const struct rk_mpp_aux_irq_desc *desc = &match->aux_irqs[i];

		if (!desc->name || !desc->handler)
			return -EINVAL;
		aux->irq = platform_get_irq(pdev, desc->index);
		if (aux->irq < 0)
			return aux->irq;
		aux->hw = hw;
		aux->desc = desc;
		ret = devm_request_irq(dev, aux->irq, rk_mpp_hw_aux_irq, 0,
				       desc->name, aux);
		if (ret)
			return ret;
		aux->registered = true;
	}

	ret = rk_mpp_iommu_register_fault_handler(hw);
	if (ret)
		return ret;

	ret = rk_mpp_dma_group_register(hw);
	if (ret)
		goto err_unregister_fault_handler;

	mutex_lock(&rk_mpp_srv.hw_lock);
	if (match->alias) {
		alias_id = of_alias_get_id(dev->of_node, match->alias);
	} else {
		alias_id = -ENODEV;
	}
	ret = rk_mpp_alloc_core_id_locked(&rk_mpp_srv, match, alias_id);
	if (ret < 0)
		goto err_unlock_identity;
	hw->core_id = ret;
	ret = rk_mpp_validate_core_mask_locked(&rk_mpp_srv, match,
					       hw->ccu_node, hw->core_mask);
	if (ret)
		goto err_unlock_identity;
	ret = rk_mpp_hw_init_cluster_locked(hw);
	if (ret)
		goto err_unlock_identity;
	hw->online = true;
	list_add_tail(&hw->link, &rk_mpp_srv.hw_list);
	WARN_ON_ONCE(hw->cluster &&
		     !rk_mpp_cluster_contains_published_view_locked(&rk_mpp_srv,
							       hw->cluster));
	hard_ccu_dma_ready =
		rk_mpp_rkvdec2_hard_ccu_dma_ready_locked(&rk_mpp_srv, hw);
	rk_mpp_refresh_hw_support_locked(&rk_mpp_srv);
	mutex_unlock(&rk_mpp_srv.hw_lock);
	if (!hard_ccu_dma_ready)
		dev_err(dev,
			"hard-CCU decoder cores do not share one DMA/IOMMU domain; hardware support disabled\n");

	platform_set_drvdata(pdev, hw);

	dev_info(dev, "bound %s core %d hw_id %#x irq %d regs %d clocks %d%s%s\n",
		 match->name, hw->core_id, hw->hw_id, hw->irq,
		 hw->num_regs, hw->num_clks,
		 hw->ccu_node ? " ccu-gated" : "",
		 rk_mpp_rkvdec2_soft_ccu_enabled(hw) ? " soft-ccu" :
		 rk_mpp_rkvdec2_hard_ccu_enabled(hw) ? " hard-ccu" : "");

	return 0;

err_unlock_identity:
	mutex_unlock(&rk_mpp_srv.hw_lock);
	rk_mpp_dma_group_unregister(hw);
err_unregister_fault_handler:
	while (rk_mpp_iommu_unregister_fault_handler(hw, true)) {
		dev_crit(dev,
			 "probe unwind blocked until IOMMU callback ownership is released\n");
		msleep(1000);
	}

	return dev_err_probe(dev, ret,
			     "duplicate, invalid, or exhausted core identity\n");
}

/*
 * Is a HARD-CCU descriptor chain in flight on this coordinator?  Only HARD
 * jobs are ever listed on one, and a job stays listed until it is retired.
 */
static bool rk_mpp_hw_has_ccu_chain(struct rk_mpp_hw *ccu)
{
	struct rk_mpp_cluster *cluster = READ_ONCE(ccu->cluster);

	lockdep_assert_held(&ccu->ccu_recovery_lock);

	return !rk_mpp_cluster_validate_ccu(cluster, ccu) &&
	       rk_mpp_cluster_ccu_has_jobs(cluster, ccu);
}

static void rk_mpp_hw_remove(struct platform_device *pdev)
{
	struct rk_mpp_hw *hw = platform_get_drvdata(pdev);
	struct rk_mpp_hw *ccu = NULL;
	struct rk_mpp_cluster_recovery_result ccu_recovery;
	bool ccu_was_online = false;
	bool dma_unquiesced = false;
	unsigned int stop_attempt = 0;
	int stop_ret = 0;

	mutex_lock(&rk_mpp_srv.hw_lock);
	WRITE_ONCE(hw->online, false);
	list_del_init(&hw->link);
	rk_mpp_refresh_hw_support_locked(&rk_mpp_srv);
	mutex_unlock(&rk_mpp_srv.hw_lock);

	/* Only a hard-CCU chain can hold this core's work in another core's job. */
	if (hw->match->contributes_support && hw->ccu_node &&
	    rk_mpp_rkvdec2_hard_ccu_enabled(hw)) {
		/*
		 * An active job pins its exact coordinator even after that CCU
		 * has been made offline or removed from the service list.
		 */
		ccu = rk_mpp_hw_get_active_ccu_if(hw, NULL, 0);
		if (!ccu)
			ccu = rk_mpp_hw_get_ccu_for_core(hw->srv, hw);
	}
retry_stop:
	dma_unquiesced = false;
	stop_ret = 0;
	if (ccu) {
		mutex_lock(&rk_mpp_srv.hw_lock);
		if (ccu->online && !list_empty(&ccu->link)) {
			WRITE_ONCE(ccu->online, false);
			ccu_was_online = true;
			rk_mpp_refresh_hw_support_locked(&rk_mpp_srv);
		}
		mutex_unlock(&rk_mpp_srv.hw_lock);
	}

	if (ccu) {
		mutex_lock(&ccu->ccu_recovery_lock);
		stop_ret = rk_mpp_rkvdec2_force_stop_ccu(ccu, &ccu_recovery);
		if (!stop_ret)
			stop_ret = rk_mpp_hw_abort_ccu_dependents(ccu,
								  &ccu_recovery, -ENODEV,
								  RK_MPP_TRANSITION_REMOVE);
		if (stop_ret) {
			dma_unquiesced = true;
			rk_mpp_hw_handle_reset_failure(hw, stop_ret);
		}
		mutex_unlock(&ccu->ccu_recovery_lock);
	} else if (!hw->match->contributes_support) {
		bool chain;

		/*
		 * Encoder and soft-CCU jobs run outside the coordinator and are
		 * stopped core by core; only a chain has a group stop to prove.
		 */
		mutex_lock(&hw->ccu_recovery_lock);
		chain = rk_mpp_hw_has_ccu_chain(hw);
		if (chain)
			stop_ret = rk_mpp_rkvdec2_force_stop_ccu(hw,
								 &ccu_recovery);
		if (!stop_ret)
			stop_ret = rk_mpp_hw_abort_ccu_dependents(hw,
								  chain ? &ccu_recovery :
								  NULL, -ENODEV,
								  RK_MPP_TRANSITION_REMOVE);
		if (stop_ret)
			dma_unquiesced = true;
		mutex_unlock(&hw->ccu_recovery_lock);
	}
	rk_mpp_hw_abort_queued(hw, -ENODEV, RK_MPP_TRANSITION_REMOVE);
	if (!dma_unquiesced) {
		stop_ret = rk_mpp_hw_abort_active(hw, -ENODEV,
						  RK_MPP_TRANSITION_REMOVE);
		if (stop_ret)
			dma_unquiesced = true;
	}
	/*
	 * A submitter already holding run_lock can arm timeout_work after
	 * abort_active()'s initial cancellation but before its job is taken.
	 * With online already false, no new submit can pass after this drain.
	 */
	rk_mpp_hw_cancel_timeout_sync(hw);
	if (rk_mpp_hw_has_quarantined_activation(hw)) {
		dma_unquiesced = true;
		if (!stop_ret)
			stop_ret = -EUCLEAN;
	}
	if (dma_unquiesced) {
		if (!(stop_attempt++ % 10))
			dev_crit(hw->dev,
				 "unbind retrying: active DMA is not yet stopped or isolated\n");
		/*
		 * Keep the initial hardware reference and provider callback
		 * alive while retrying. Returning would let devres free
		 * MMIO/IRQs below a DMA master whose quiescence was not proved.
		 */
		msleep(1000);
		goto retry_stop;
	}
	while (rk_mpp_iommu_unregister_fault_handler(hw, true)) {
		if (!(stop_attempt++ % 10))
			dev_crit(hw->dev,
				 "unbind retrying until IOMMU callback ownership is released\n");
		msleep(1000);
	}
	if (ccu) {
		if (ccu_was_online && !dma_unquiesced) {
			mutex_lock(&rk_mpp_srv.hw_lock);
			if (!list_empty(&ccu->link))
				WRITE_ONCE(ccu->online, true);
			rk_mpp_refresh_hw_support_locked(&rk_mpp_srv);
			mutex_unlock(&rk_mpp_srv.hw_lock);
		}
		rk_mpp_hw_put(ccu);
	}
	rk_mpp_hw_put(hw);
	wait_for_completion(&hw->released);
	if (hw->irq_registered) {
		/* The fail-fast handler makes balancing safe before IRQ teardown. */
		rk_mpp_hw_restore_irq_depth(hw);
		devm_free_irq(&pdev->dev, hw->irq, hw);
		hw->irq_registered = false;
	}
	for (u32 i = 0; i < hw->aux_irq_count; i++) {
		struct rk_mpp_aux_irq *aux = &hw->aux_irqs[i];

		if (!aux->registered)
			continue;
		devm_free_irq(&pdev->dev, aux->irq, aux);
		aux->registered = false;
	}
	mutex_lock(&rk_mpp_srv.hw_lock);
	WARN_ON_ONCE(rk_mpp_cluster_unregister_member_locked(hw));
	mutex_unlock(&rk_mpp_srv.hw_lock);
	rk_mpp_dma_group_unregister(hw);
}

static void rk_mpp_hw_set_suspend_online(struct rk_mpp_hw *hw, bool online)
{
	mutex_lock(&rk_mpp_srv.hw_lock);
	if (!list_empty(&hw->link))
		WRITE_ONCE(hw->online, online);
	rk_mpp_refresh_hw_support_locked(&rk_mpp_srv);
	mutex_unlock(&rk_mpp_srv.hw_lock);
}

static int rk_mpp_iommu_sync_registered_handler(struct rk_mpp_hw *hw)
{
	if (!hw->iommu_fault_handler_registered)
		return 0;

	switch (READ_ONCE(hw->iommu_provider)) {
	case RK_MPP_IOMMU_ROCKCHIP:
		return rockchip_iommu_sync_fault_handler(hw->dev);
	case RK_MPP_IOMMU_VSI:
		return vsi_iommu_sync_fault_handler(hw->dev);
	default:
		return -ENODEV;
	}
}

static int rk_mpp_hw_suspend(struct device *dev)
{
	struct rk_mpp_hw *hw = dev_get_drvdata(dev);
	unsigned long flags;
	bool busy;
	int ret;

	if (!hw)
		return 0;

	hw->suspend_was_online = READ_ONCE(hw->online);
	rk_mpp_hw_set_suspend_online(hw, false);

	mutex_lock(&hw->run_lock);
	spin_lock_irqsave(&hw->lock, flags);
	busy = rk_mpp_hw_active_job_locked(hw) ||
	       hw->iommu_fault_pending;
	spin_unlock_irqrestore(&hw->lock, flags);
	busy |= atomic_read(&hw->queued_job_count) > 0;
	busy |= atomic_read(&hw->power_count) > 0;
	mutex_unlock(&hw->run_lock);
	if (busy) {
		ret = -EBUSY;
		goto restore_online;
	}

	rk_mpp_hw_cancel_timeout_sync(hw);
	flush_work(&hw->iommu_fault_work);
	if (hw->iommu_provider == RK_MPP_IOMMU_VSI) {
		ret = vsi_iommu_prepare_dma(hw->dev);
		if (ret == -EBUSY) {
			flush_work(&hw->iommu_fault_work);
			ret = vsi_iommu_prepare_dma(hw->dev);
		}
		if (ret)
			goto restore_online;
	}
	ret = rk_mpp_iommu_sync_registered_handler(hw);
	if (ret)
		goto restore_online;
	flush_work(&hw->iommu_fault_work);

	/*
	 * The device is offline, so the second check closes the interval in
	 * which a provider callback already in flight could publish fault work
	 * after the first idle snapshot.
	 */
	mutex_lock(&hw->run_lock);
	spin_lock_irqsave(&hw->lock, flags);
	busy = rk_mpp_hw_active_job_locked(hw) ||
	       hw->iommu_fault_pending;
	spin_unlock_irqrestore(&hw->lock, flags);
	busy |= atomic_read(&hw->queued_job_count) > 0;
	busy |= atomic_read(&hw->power_count) > 0;
	mutex_unlock(&hw->run_lock);
	if (busy) {
		ret = -EBUSY;
		goto restore_online;
	}

	ret = rk_mpp_iommu_unregister_fault_handler(hw, true);
	if (ret) {
		rk_mpp_hw_handle_reset_failure(hw, ret);
		goto restore_online;
	}
	hw->suspend_fault_handler_unregistered = true;
	hw->suspend_irq_disabled = rk_mpp_hw_disable_irq(hw);
	ret = pm_runtime_force_suspend(dev);
	if (ret) {
		int register_ret;

		rk_mpp_hw_enable_irq(hw, hw->suspend_irq_disabled);
		hw->suspend_irq_disabled = false;
		register_ret = rk_mpp_iommu_register_fault_handler(hw);
		if (!register_ret)
			hw->suspend_fault_handler_unregistered = false;
		else
			rk_mpp_hw_handle_reset_failure(hw, register_ret);
		goto restore_online;
	}

	return 0;

restore_online:
	if (hw->suspend_was_online && !READ_ONCE(hw->recovery_failed) &&
	    !READ_ONCE(hw->terminally_stopped)) {
		rk_mpp_hw_set_suspend_online(hw, true);
		schedule_work(&hw->srv->sched_work);
	}
	return ret;
}

static int rk_mpp_hw_resume(struct device *dev)
{
	struct rk_mpp_hw *hw = dev_get_drvdata(dev);
	int ret;

	if (!hw)
		return 0;

	ret = pm_runtime_force_resume(dev);
	if (ret)
		return ret;
	if (hw->suspend_fault_handler_unregistered) {
		ret = rk_mpp_iommu_register_fault_handler(hw);
		if (ret) {
			rk_mpp_hw_handle_reset_failure(hw, ret);
			return ret;
		}
		hw->suspend_fault_handler_unregistered = false;
	}
	rk_mpp_hw_enable_irq(hw, hw->suspend_irq_disabled);
	hw->suspend_irq_disabled = false;

	if (hw->suspend_was_online && !READ_ONCE(hw->recovery_failed) &&
	    !READ_ONCE(hw->terminally_stopped)) {
		rk_mpp_hw_set_suspend_online(hw, true);
		schedule_work(&hw->srv->sched_work);
	}

	return 0;
}

/*
 * A HARD-CCU chain is one DMA engine spanning every core its coordinator may
 * dispatch to, including a peer whose software active slot is empty.  The
 * per-core abort only pulses the owner core's reset, which proves nothing
 * about the peer executing the descriptor, so shutting down any member has to
 * end the whole chain first: stop the coordinator and reset the group as
 * remove and recovery do, then retire every listed job on that group proof.
 *
 * Only HARD jobs are ever listed on a coordinator and a job stays listed
 * until it has been retired, so an empty list means no chain is in flight.
 * Nothing is touched then: with @hw already offline no later chain can start
 * on it or include it in a work mask, and the remaining members repeat this
 * from their own shutdown.  SOFT and direct cores never list a job and keep
 * the plain per-core abort.
 */
static int rk_mpp_hw_shutdown_hard_ccu(struct rk_mpp_hw *hw)
{
	struct rk_mpp_cluster_recovery_result group;
	struct rk_mpp_hw *ccu = NULL;
	int ret = 0;

	if (!hw->match->contributes_support) {
		ccu = hw;
		rk_mpp_hw_get(ccu);
	} else if (rk_mpp_rkvdec2_hard_ccu_enabled(hw)) {
		/* An active job pins its exact coordinator even once offline. */
		ccu = rk_mpp_hw_get_active_ccu_if(hw, NULL, 0);
		if (!ccu)
			ccu = rk_mpp_hw_get_ccu_for_core(hw->srv, hw);
	}
	if (!ccu)
		return 0;

	mutex_lock(&ccu->ccu_recovery_lock);
	if (rk_mpp_hw_has_ccu_chain(ccu)) {
		ret = rk_mpp_rkvdec2_force_stop_ccu(ccu, &group);
		if (!ret)
			ret = rk_mpp_hw_abort_ccu_dependents(ccu, &group,
							     -ESHUTDOWN,
							     RK_MPP_TRANSITION_SHUTDOWN);
		/* @hw is offline, so it is not among those dependents. */
		if (!ret && ccu != hw)
			ret = rk_mpp_hw_abort_active_recovery_locked(hw, ccu,
								     -ESHUTDOWN,
								     RK_MPP_TRANSITION_SHUTDOWN,
								     &group);
	}
	mutex_unlock(&ccu->ccu_recovery_lock);
	rk_mpp_hw_put(ccu);

	return ret;
}

static void rk_mpp_hw_shutdown(struct platform_device *pdev)
{
	struct rk_mpp_hw *hw = platform_get_drvdata(pdev);
	unsigned int stop_attempt = 0;
	int stop_ret;

	if (!hw)
		return;

	rk_mpp_hw_set_suspend_online(hw, false);
	rk_mpp_hw_abort_queued(hw, -ESHUTDOWN,
			       RK_MPP_TRANSITION_SHUTDOWN);
retry_stop:
	/*
	 * A failed coordinator stop leaves its jobs in their slots.  Do not let
	 * the per-core abort retire one of them on a core-only proof.
	 */
	stop_ret = rk_mpp_hw_shutdown_hard_ccu(hw);
	if (!stop_ret)
		stop_ret = rk_mpp_hw_abort_active(hw, -ESHUTDOWN,
						  RK_MPP_TRANSITION_SHUTDOWN);
	rk_mpp_hw_cancel_timeout_sync(hw);
	if (rk_mpp_hw_has_quarantined_activation(hw)) {
		dev_crit(hw->dev,
			 "shutdown retaining quarantined DMA ownership until reboot\n");
		rk_mpp_hw_disable_irq(hw);
		return;
	}
	if (stop_ret) {
		if (!(stop_attempt++ % 10))
			dev_crit(hw->dev,
				 "shutdown retrying until active DMA is stopped or isolated: %d\n",
				 stop_ret);
		msleep(1000);
		goto retry_stop;
	}

	rk_mpp_hw_disable_irq(hw);
	while (rk_mpp_iommu_unregister_fault_handler(hw, true)) {
		if (!(stop_attempt++ % 10))
			dev_crit(hw->dev,
				 "shutdown retrying until IOMMU callback ownership is released\n");
		msleep(1000);
	}
}

static DEFINE_SIMPLE_DEV_PM_OPS(rk_mpp_hw_pm_ops,
				rk_mpp_hw_suspend, rk_mpp_hw_resume);

static struct platform_driver rk_mpp_hw_driver = {
	.probe = rk_mpp_hw_probe,
	.remove = rk_mpp_hw_remove,
	.shutdown = rk_mpp_hw_shutdown,
	.driver = {
		.name = "rk-mpp-rewrite-hw",
		.of_match_table = rk_mpp_hw_of_match,
		.pm = pm_ptr(&rk_mpp_hw_pm_ops),
	},
};

static int rk_mpp_runtime_register(void)
{
	atomic64_t *av1_observed_max_ns =
		&rk_mpp_srv.av1_vcd_to_afbc_observed_max_ns;
	atomic_t *av1_observed_at_quiesce =
		&rk_mpp_srv.av1_afbc_observed_at_quiesce_count;
	atomic_t *av1_not_observed_at_quiesce =
		&rk_mpp_srv.av1_afbc_not_observed_at_quiesce_count;
	int ret;

	rk_mpp_service_state_init(&rk_mpp_srv);

	ret = platform_driver_register(&rk_mpp_hw_driver);
	if (ret)
		return ret;

	rk_mpp_srv.miscdev.minor = MISC_DYNAMIC_MINOR;
	rk_mpp_srv.miscdev.name = "mpp_service";
	rk_mpp_srv.miscdev.fops = &rk_mpp_fops;

	ret = misc_register(&rk_mpp_srv.miscdev);
	if (ret)
		goto err_unregister_hw;

	ret = rk_mpp_create_procfs(&rk_mpp_srv);
	if (ret)
		goto err_deregister_misc;

	rk_mpp_srv.debugfs_root = debugfs_create_dir("rk_mpp_rewrite", NULL);
	debugfs_create_file("state", 0400, rk_mpp_srv.debugfs_root,
			    &rk_mpp_srv, &rk_mpp_debug_state_fops);
	debugfs_create_file("events", 0600, rk_mpp_srv.debugfs_root,
			    &rk_mpp_srv, &rk_mpp_debug_events_fops);
	debugfs_create_u32("trace_mask", 0644, rk_mpp_srv.debugfs_root,
			   &rk_mpp_srv.debug_trace_mask);
	debugfs_create_u32("hw_support", 0444, rk_mpp_srv.debugfs_root,
			   &rk_mpp_srv.hw_support);
	debugfs_create_u32("bound_hw_count", 0444, rk_mpp_srv.debugfs_root,
			   &rk_mpp_srv.bound_hw_count);
	debugfs_create_atomic_t("ioctl_count", 0444, rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.ioctl_count);
	debugfs_create_atomic_t("unsupported_count", 0444, rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.unsupported_count);
	debugfs_create_atomic_t("rejected_job_count", 0444,
				rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.rejected_job_count);
	debugfs_create_atomic_t("import_count", 0444, rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.import_count);
	debugfs_create_atomic_t("submitted_job_count", 0444,
				rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.submitted_job_count);
	debugfs_create_atomic_t("scheduled_job_count", 0444,
				rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.scheduled_job_count);
	rk_mpp_debugfs_create_core_counts("scheduled",
					  rk_mpp_srv.scheduled_core_count);
	debugfs_create_atomic_t("dispatched_job_count", 0444,
				rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.dispatched_job_count);
	rk_mpp_debugfs_create_core_counts("dispatched",
					  rk_mpp_srv.dispatched_core_count);
	debugfs_create_atomic_t("started_job_count", 0444,
				rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.started_job_count);
	debugfs_create_atomic_t("completed_job_count", 0444,
				rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.completed_job_count);
	debugfs_create_atomic_t("failed_job_count", 0444,
				rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.failed_job_count);
	debugfs_create_atomic_t("aborted_job_count", 0444,
				rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.aborted_job_count);
	debugfs_create_atomic_t("reset_count", 0444, rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.reset_count);
	rk_mpp_debugfs_create_core_counts("reset",
					  rk_mpp_srv.reset_core_count);
	debugfs_create_atomic_t("recovery_failure_count", 0444,
				rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.recovery_failure_count);
	debugfs_create_atomic_t("quarantine_count", 0444,
				rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.quarantine_count);
	debugfs_create_atomic_t("reset_deassert_contended_count", 0444,
				rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.reset_deassert_contended_count);
	debugfs_create_atomic_t("reset_deassert_count", 0444,
				rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.reset_deassert_count);
	rk_mpp_debugfs_create_core_counts("reset_deassert",
					  rk_mpp_srv.reset_deassert_core_count);
	debugfs_create_atomic_t("irq_count", 0444, rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.irq_count);
	debugfs_create_atomic_t("rkvdec_bus_not_idle_count", 0444,
				rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.rkvdec_bus_not_idle_count);
	debugfs_create_atomic_t("spurious_irq_count", 0444,
				rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.spurious_irq_count);
	rk_mpp_debugfs_create_core_counts("started",
					  rk_mpp_srv.started_core_count);
	rk_mpp_debugfs_create_atomic64("hw_total_ns", &rk_mpp_srv.hw_total_ns);
	rk_mpp_debugfs_create_atomic64("hw_max_ns", &rk_mpp_srv.hw_max_ns);
	rk_mpp_debugfs_create_core_times("hw_total_ns",
					 rk_mpp_srv.hw_total_core_ns);
	rk_mpp_debugfs_create_core_times("hw_max_ns",
					 rk_mpp_srv.hw_max_core_ns);
	debugfs_create_atomic_t("queued_job_count", 0444,
				rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.queued_job_count);
	debugfs_create_atomic_t("timeout_count", 0444, rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.timeout_count);
	debugfs_create_atomic_t("iommu_fault_count", 0444,
				rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.iommu_fault_count);
	debugfs_create_atomic_t("iommu_refresh_count", 0444,
				rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.iommu_refresh_count);
	debugfs_create_atomic_t("iommu_idle_fault_count", 0444,
				rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.iommu_idle_fault_count);
	debugfs_create_atomic_t("av1_afbc_irq_count", 0444,
				rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.av1_afbc_irq_count);
	debugfs_create_atomic_t("av1_afbc_prestart_status_count", 0444,
				rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.av1_afbc_prestart_status_count);
	debugfs_create_atomic_t("av1_afbc_stale_status_timeout_count", 0444,
				rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.av1_afbc_stale_status_timeout_count);
	debugfs_create_atomic_t("av1_afbc_before_vcd_count", 0444,
				rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.av1_afbc_before_vcd_count);
	debugfs_create_atomic_t("av1_afbc_observed_at_vcd_count", 0444,
				rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.av1_afbc_observed_at_vcd_count);
	debugfs_create_atomic_t("av1_afbc_after_vcd_count", 0444,
				rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.av1_afbc_after_vcd_count);
	debugfs_create_atomic_t("av1_afbc_not_observed_at_vcd_count", 0444,
				rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.av1_afbc_not_observed_at_vcd_count);
	debugfs_create_atomic_t("av1_afbc_observed_at_quiesce_count", 0444,
				rk_mpp_srv.debugfs_root,
				av1_observed_at_quiesce);
	debugfs_create_atomic_t("av1_afbc_not_observed_at_quiesce_count", 0444,
				rk_mpp_srv.debugfs_root,
				av1_not_observed_at_quiesce);
	debugfs_create_atomic_t("av1_reset_idle_unproven_count", 0444,
				rk_mpp_srv.debugfs_root,
				&rk_mpp_srv.av1_reset_idle_unproven_count);
	rk_mpp_debugfs_create_atomic64("av1_vcd_to_afbc_observed_max_ns",
				       av1_observed_max_ns);

	pr_info("registered /dev/mpp_service (%s), hw_support=0x%08x\n",
		RK_MPP_REWRITE_VERSION, rk_mpp_srv.hw_support);

	rk_mpp_runtime_registered = true;
	return 0;

err_deregister_misc:
	misc_deregister(&rk_mpp_srv.miscdev);
err_unregister_hw:
	platform_driver_unregister(&rk_mpp_hw_driver);
	rk_mpp_clusters_destroy(&rk_mpp_srv);
	rk_mpp_reset_domains_destroy(&rk_mpp_srv);
	rk_mpp_dma_groups_destroy();
	WRITE_ONCE(rk_mpp_srv.debug_ready, false);
	return ret;
}

static void rk_mpp_runtime_unregister(void)
{
	if (!rk_mpp_runtime_registered)
		return;

	rk_mpp_runtime_registered = false;
	rk_mpp_remove_procfs(&rk_mpp_srv);
	debugfs_remove_recursive(rk_mpp_srv.debugfs_root);
	misc_deregister(&rk_mpp_srv.miscdev);
	platform_driver_unregister(&rk_mpp_hw_driver);
	rk_mpp_clusters_destroy(&rk_mpp_srv);
	rk_mpp_reset_domains_destroy(&rk_mpp_srv);
	rk_mpp_dma_groups_destroy();
	flush_work(&rk_mpp_srv.sched_work);
	WRITE_ONCE(rk_mpp_srv.debug_ready, false);
}

static int __init rk_mpp_init(void)
{
	return rk_mpp_runtime_register();
}

static void __exit rk_mpp_exit(void)
{
	rk_mpp_runtime_unregister();
}

module_init(rk_mpp_init);
module_exit(rk_mpp_exit);

MODULE_IMPORT_NS("DMA_BUF");
MODULE_DESCRIPTION("Minimal Rockchip MPP service compatibility rewrite");
MODULE_AUTHOR("Yi Ding <yi.s.ding@gmail.com>");
MODULE_LICENSE("GPL");
MODULE_VERSION(RK_MPP_REWRITE_VERSION);
