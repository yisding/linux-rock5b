/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_H__
#define __MPP_H__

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

/* The message layout that userspace was built against. */
static_assert(sizeof(struct mpp_request) == 24);
static_assert(offsetof(struct mpp_request, data_ptr) == 16);

/* One decoded message.  In struct mpp_request, @data is a plain u64. */
struct rk_mpp_request {
	u32 cmd;
	u32 flags;
	u32 size;
	u32 offset;
	void __user *data;
};

#define RK_MPP_REWRITE_VERSION		"rk3588-mpp-rewrite-0.2"
#define RK_MPP_MAX_MSG_NUM		16
#define RK_MPP_MAX_REG_TRANS_NUM	80
#define RK_MPP_MAX_HW_REGS		4
#define RK_MPP_MAX_REGIONS		RK_MPP_MAX_HW_REGS
#define RK_MPP_MAX_REG_REQS		(RK_MPP_MAX_MSG_NUM * \
					 RK_MPP_MAX_REGIONS)

#define RK_MPP_MAX_JOB_PAYLOAD		(128 * 1024)
#define RK_MPP_MAX_RCB_ELEMS		16
#define RK_MPP_RKVENC_MAX_SLICE_FIFO	256
#define RK_MPP_RKVENC_MAX_DCHS_CORES	4
#define RK_MPP_RKVDEC_MAX_CCU_CORES	4
#define RK_MPP_RKVDEC_PERF_SEL_NUM	64
#define RK_MPP_CODEC_INFO_MAX		11
#define RK_MPP_DEC_INFO_WIDTH		1
#define RK_MPP_DEC_INFO_HEIGHT		2
#define RK_MPP_DEC_INFO_BITDEPTH	4

enum rk_mpp_device_type {
	RK_MPP_DEVICE_AV1DEC	= 4,
	RK_MPP_DEVICE_RKVDEC	= 9,
	RK_MPP_DEVICE_RKVENC	= 16,
	RK_MPP_DEVICE_BUTT	= 30,
};

struct rk_mpp_import {
	struct list_head link;
	struct rk_mpp_service *srv;
	int fd;
	struct device *dev;
	u64 dma_group_id;	/* the group @iova is valid in, 0 without one */
	struct dma_buf *dmabuf;
	struct dma_buf_attachment *attach;
	struct sg_table *sgt;
	dma_addr_t iova;
	refcount_t refs;
};

/* A row buffer: the address register it belongs to, and its size. */
struct rk_mpp_rcb_desc {
	u32 index;
	u32 size;
};

struct rk_mpp_activation;
struct rk_mpp_backend_ops;
struct rk_mpp_hw;
struct rk_mpp_hw_match;
struct rk_mpp_job;
struct rk_mpp_reg_layout;
struct rk_mpp_service;

#include "mpp_debug.h"
#include "mpp_hw.h"
#include "mpp_iommu.h"
#include "mpp_irq.h"
#include "mpp_power.h"
#include "mpp_reset.h"
#include "mpp_topology.h"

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

enum rk_mpp_end_reason {
	RK_MPP_END_NONE,
	RK_MPP_END_START_FAILURE,
	RK_MPP_END_IRQ,
	RK_MPP_END_CCU_DONE,
	RK_MPP_END_TIMEOUT,
	RK_MPP_END_IOMMU_FAULT,
	RK_MPP_END_SESSION_RESET,
	RK_MPP_END_SESSION_CLOSE,
	RK_MPP_END_REMOVE,
	RK_MPP_END_SHUTDOWN,
	RK_MPP_END_CCU_DEPENDENT_ABORT,
	RK_MPP_END_RETRY_REPLACED,
	RK_MPP_END_COUNT,
};

struct rk_mpp_rkvenc_dchs_entry {
	struct rk_mpp_job *job;
	u64 val;
	u8 txid_orig;
};

struct rk_mpp_reg_region_desc {
	u32 abi_offset;
	u32 size;
};

struct rk_mpp_reg_layout {
	u32 region_count;
	struct rk_mpp_reg_region_desc regions[RK_MPP_MAX_REGIONS];
};

struct rk_mpp_hw_match {
	const char *name;
	const char *alias;
	const char *ccu_compatible;
	enum rk_mpp_device_type type;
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

/*
 * Exact active-slot reference ownership. A nonempty token owns the one
 * activation/job reference pair transferred out of hw->active_ref. It may only
 * restore that pair, release it after cleanup, or transfer it to the service
 * quarantine list. Retry predecessor tokens use the separate owning type above
 * because their closure rules differ from ordinary terminal claims.
 */
struct rk_mpp_activation_claim_token {
	struct rk_mpp_activation_ref ref;
	enum rk_mpp_end_reason reason;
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
	enum rk_mpp_end_reason transition_reason;
	/* The strongest reason reported so far; written under session->lock. */
	enum rk_mpp_end_reason outcome_reason;
	int outcome_result;
	bool outcome_finalized;
	u64 generation;
	unsigned long watchdog_deadline;
	bool watchdog_deadline_valid;
	struct rk_mpp_activation_closure closure;
	struct rk_mpp_activation_resources resources;
};

/**
 * struct rk_mpp_backend_ops - what one kind of core does its own way
 * @init: finish probing the core.  It may replace the core's @ops and set its
 *	  @group_ops.  May be NULL.
 * @prepare: complete a job's register image, before it is checked and queued.
 *	     May be NULL.
 * @validate: refuse a register image that must not reach the hardware
 * @submit: start a job
 * @stop: stop the core under a running job and make it usable again; run_lock
 *	  held.  NULL: rk_mpp_hw_stop_and_recover() is enough.
 * @release: give back what the job holds besides its core.  Also runs for a job
 *	     that never started, and may run twice.  May be NULL.
 * @irq: hard interrupt; io.lock held
 * @thread: threaded half of @irq
 * @quiesce_aux_irqs: silence the auxiliary lines at their source.  May be NULL.
 */
struct rk_mpp_backend_ops {
	int (*init)(struct rk_mpp_hw *hw);
	void (*prepare)(struct rk_mpp_job *job);
	int (*validate)(struct rk_mpp_job *job);
	int (*submit)(struct rk_mpp_job *job);
	int (*stop)(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
		    struct rk_mpp_cluster_recovery_result *result);
	void (*release)(struct rk_mpp_job *job);
	irqreturn_t (*irq)(struct rk_mpp_hw *hw,
			   const struct rk_mpp_irq_register_lease *lease);
	irqreturn_t (*thread)(struct rk_mpp_hw *hw);
	void (*quiesce_aux_irqs)(struct rk_mpp_hw *hw);
};

/**
 * struct rk_mpp_group_ops - one engine that is spread over several cores
 * @can_serve: may @hw take jobs beside the cores that are online now?
 *	       hw_lock held.
 * @fault_owner: the core whose job caused the IOMMU fault that @source
 *		 reported.  @fault_hws lists all cores and is locked;
 *		 @descriptor gets the descriptor the hardware was working on, or
 *		 stays 0.  Runs in hard interrupt context.
 *
 * Only a decoder whose coordinator schedules the frames by itself (hard CCU)
 * has these; rk_mpp_hw.group_ops is NULL for every other core.
 */
struct rk_mpp_group_ops {
	bool (*can_serve)(struct rk_mpp_hw *hw);
	struct rk_mpp_hw *(*fault_owner)(struct rk_mpp_hw *source,
					 struct list_head *fault_hws,
					 u32 *descriptor);
};

/**
 * struct rk_mpp_hw - one core, or the coordinator (CCU) of several
 * @dev: the device; constant like everything down to @hw_id
 * @srv: the service
 * @match: what the driver knows about this kind of device
 * @ops: what this kind of core does its own way; never NULL
 * @group_ops: set if the core is one part of a larger engine, else NULL
 * @ccu_node: the coordinator's device tree node, if the core has one
 * @ccu_mode: "soft" or "hard" for a decoder with a coordinator, else NULL.
 *	      Only for people to read; the code goes by @ops and @group_ops.
 * @regs: the register blocks
 * @reg_size: their sizes
 * @num_regs: how many there are
 * @core_id: number of the core among those of its kind
 * @core_mask: the bit that means this core in the coordinator's registers
 * @hw_id: value of the version register
 * @run_lock: held to start or to end this core's job
 * @io: when an interrupt handler may touch registers
 * @power: clocks, resets, power domain
 * @irq: interrupt lines
 * @iommu: how the core reaches memory
 * @admit: may it get work, and who still uses it
 * @rcb: row buffers
 * @sleep: what suspend has to give back
 */
struct rk_mpp_hw {
	struct device *dev;
	struct rk_mpp_service *srv;
	const struct rk_mpp_hw_match *match;
	const struct rk_mpp_backend_ops *ops;
	const struct rk_mpp_group_ops *group_ops;
	struct device_node *ccu_node;
	const char *ccu_mode;
	void __iomem *regs[RK_MPP_MAX_HW_REGS];
	resource_size_t reg_size[RK_MPP_MAX_HW_REGS];
	int num_regs;
	int core_id;
	u32 core_mask;
	u32 hw_id;

	struct mutex run_lock;
	struct rk_mpp_hw_io io;
	struct rk_mpp_hw_power power;
	struct rk_mpp_hw_irq irq;
	struct rk_mpp_hw_iommu iommu;
	struct rk_mpp_hw_admit admit;
	struct rk_mpp_hw_rcb rcb;
	struct rk_mpp_hw_sleep sleep;

	/* The job on the core. */
	spinlock_t lock;
	struct rk_mpp_activation_ref active_ref;
	struct rk_mpp_activation_ref timeout_ref;
	u64 activation_generation_seq;
	struct delayed_work timeout_work;
	struct work_struct iommu_fault_work;
	bool iommu_fault_pending;
	u64 iommu_fault_generation;

	/* AV1 with compressed output; under irq.aux_lock. */
	u64 av1_afbc_armed_generation;
	u64 av1_afbc_status_generation;
	u64 av1_start_ns;
	u64 av1_afbc_status_ns;
	u64 av1_vcd_irq_ns;

	/* The decoder's coordinator. */
	struct mutex ccu_recovery_lock; /* serializes shared-CCU recovery/admission */
	struct list_head rkvdec_ccu_jobs;
	void *rkvdec_link_vaddr;
	dma_addr_t rkvdec_link_iova;
	unsigned long *rkvdec_link_used;
	u32 rkvdec_link_node_size;
	u32 rkvdec_link_capacity;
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
	u64 dma_group_seq; /* last dma_group id handed out; dma_group_lock */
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
	struct rk_mpp_counters counters;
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
	u64 codec_info[RK_MPP_CODEC_INFO_MAX];
	bool initialized;
};

struct rk_mpp_job_req {
	struct rk_mpp_request req;
	void *payload;
};

struct rk_mpp_reg_offset {
	u32 index;
	u32 offset;
};

/* The address the kernel put in one register, and what keeps it valid. */
struct rk_mpp_reg_binding {
	u32 index;
	u32 offset;
	struct rk_mpp_import *import;	/* owned; NULL for the core's RCB memory */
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
	struct rk_mpp_request read_reqs[RK_MPP_MAX_REG_REQS];
	u32 read_req_count;
	struct rk_mpp_reg_offset offsets[RK_MPP_MAX_REG_TRANS_NUM];
	u32 offset_count;
	struct rk_mpp_reg_binding *bindings;
	u32 binding_count;
	u32 binding_capacity;
	struct rk_mpp_rcb_desc rcb_descs[RK_MPP_MAX_RCB_ELEMS];
	u32 rcb_count;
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

struct rk_mpp_reg_result {
	struct rk_mpp_reg_region regions[RK_MPP_MAX_REGIONS];
	u32 rkvdec_perf_sel[RK_MPP_RKVDEC_PERF_SEL_NUM];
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
	struct rk_mpp_request poll_req;
	u16 trans_table[RK_MPP_MAX_REG_TRANS_NUM];
	u32 trans_count;
	u64 codec_info[RK_MPP_CODEC_INFO_MAX];
	/* Built before rk_mpp_job_submit() queues the job; only read after. */
	struct rk_mpp_reg_image reg_image;
	struct rk_mpp_reg_result reg_result;
	struct rk_mpp_job_req reqs[RK_MPP_MAX_MSG_NUM];
};

static __always_inline struct rk_mpp_activation_resources *
rk_mpp_job_resources(const struct rk_mpp_job *job)
{
	struct rk_mpp_activation *activation =
		READ_ONCE(job->current_activation);

	return &activation->resources;
}

static inline bool rk_mpp_hw_usable(const struct rk_mpp_hw *hw)
{
	return READ_ONCE(hw->admit.online) && !READ_ONCE(hw->admit.failed);
}

#endif /* __MPP_H__ */
