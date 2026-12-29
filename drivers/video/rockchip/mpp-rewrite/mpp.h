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

/* A row buffer: the address register it belongs to, and its size. */
struct rk_mpp_rcb_desc {
	u32 index;
	u32 size;
};

struct rk_mpp_activation;
struct rk_mpp_backend_ops;
struct rk_mpp_hw;
struct rk_mpp_hw_match;
struct rk_mpp_import;
struct rk_mpp_job;
struct rk_mpp_job_req;
struct rk_mpp_reg_image;
struct rk_mpp_reg_layout;
struct rk_mpp_reg_result;
struct rk_mpp_service;
struct rk_mpp_session;

#include "mpp_debug.h"
#include "mpp_hw.h"
#include "mpp_iommu.h"
#include "mpp_irq.h"
#include "mpp_power.h"
#include "mpp_reset.h"
#include "mpp_topology.h"

struct rk_mpp_rkvenc_dchs_entry {
	struct rk_mpp_job *job;
	u64 val;
	u8 txid_orig;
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
 * @slot: that job, see mpp_slot.h
 * @io: when an interrupt handler may touch registers
 * @power: clocks, resets, power domain
 * @irq: interrupt lines
 * @iommu: how the core reaches memory
 * @admit: may it get work, and who still uses it
 * @rcb: row buffers
 * @sleep: what suspend has to give back
 * @av1: only on an AV1 core, see mpp_av1_afbc.h
 * @hard: only on a decoder core under hard CCU and on a decoder's coordinator,
 *	  see mpp_rkvdec2_hard_ccu.h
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
	struct rk_mpp_slot *slot;
	struct rk_mpp_hw_io io;
	struct rk_mpp_hw_power power;
	struct rk_mpp_hw_irq irq;
	struct rk_mpp_hw_iommu iommu;
	struct rk_mpp_hw_admit admit;
	struct rk_mpp_hw_rcb rcb;
	struct rk_mpp_hw_sleep sleep;
	struct rk_mpp_av1_hw *av1;
	struct rk_mpp_hard_ccu_hw *hard;

	/* The decoder's coordinator. */
	struct mutex ccu_recovery_lock; /* serializes shared-CCU recovery/admission */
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

static inline bool rk_mpp_hw_usable(const struct rk_mpp_hw *hw)
{
	return READ_ONCE(hw->admit.online) && !READ_ONCE(hw->admit.failed);
}

#endif /* __MPP_H__ */
