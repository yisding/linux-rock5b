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

struct rk_mpp_end;
struct rk_mpp_backend_ops;
struct rk_mpp_codec;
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

/*
 * The encoder job that uses a channel between the two encoder cores, its session
 * and register value, and the transmit number that userspace gave it.
 */
struct rk_mpp_rkvenc_dchs_entry {
	struct rk_mpp_job *job;
	u64 val;
	u8 txid_orig;
};

/**
 * struct rk_mpp_hw_match - what a device tree compatible stands for
 * @name: for logs
 * @alias: name of the device tree alias that numbers the cores
 * @ccu_compatible: compatible of the coordinator; NULL if there is none
 * @type: the client type it serves; RK_MPP_DEVICE_BUTT for a coordinator
 * @requires_clocks: probe fails without clocks
 * @requires_core_mask: probe fails without rockchip,core-mask
 * @reset_requires_terminal_isolation: a reset does not prove that the core has
 *				       stopped using memory, so a core that had
 *				       to be reset is cut off from it for good
 * @min_reg_size: how large the first register block must be
 * @codec: its registers, as userspace sees them; NULL for a coordinator
 * @aux_irqs: interrupts besides the first
 * @aux_irq_count: how many
 * @expected_hw_id: value of the version register
 * @ops: its hooks; NULL if it needs none
 */
struct rk_mpp_hw_match {
	const char *name;
	const char *alias;
	const char *ccu_compatible;
	enum rk_mpp_device_type type;
	bool requires_clocks;
	bool requires_core_mask;
	bool reset_requires_terminal_isolation;
	resource_size_t min_reg_size;
	const struct rk_mpp_codec *codec;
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
 * @validate: refuse a register image that must not reach the hardware.  May keep
 *	      what it worked out in the job.
 * @start: start @job, on a core that is locked like @group, the engine that it is
 *	   a part of; NULL if there is none.  Calls rk_mpp_hw_install_job() before
 *	   the hardware can work on the job, and rk_mpp_job_power_on() before it
 *	   touches a register.  Both are undone after an error, so just return it.
 * @stop: stop the core under a running job and make it usable again, returning
 *	  0 or an error like rk_mpp_hw_stop_and_recover(); run_lock held.  NULL:
 *	  that function is enough.
 * @release: give back what the job holds besides its core.  Also runs for a job
 *	     that never started.  May be NULL.
 * @irq: hard interrupt; io.lock held.  It leaves the status for the interrupt
 *	 thread in io.irq_status, and returns IRQ_WAKE_THREAD.
 * @progress: take what @job has produced so far; it still runs.  May add to
 *	      @status.  Return: whether the hardware has finished it.  NULL if
 *	      every interrupt says so.
 * @collect: the hardware has finished @job.  Read its registers, and set @stop if
 *	     the core must be reset before anything else runs on it.  Returns the
 *	     result of the job, 0 or an error.  These two are called by the
 *	     interrupt thread with run_lock held.
 * @quiesce_aux_irqs: silence the auxiliary lines at their source.  May be NULL.
 */
struct rk_mpp_backend_ops {
	int (*init)(struct rk_mpp_hw *hw);
	void (*prepare)(struct rk_mpp_job *job);
	int (*validate)(struct rk_mpp_job *job);
	int (*start)(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
		     struct rk_mpp_hw *group);
	int (*stop)(struct rk_mpp_hw *hw, struct rk_mpp_job *job);
	void (*release)(struct rk_mpp_job *job);
	irqreturn_t (*irq)(struct rk_mpp_hw *hw);
	bool (*progress)(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
			 u32 *status);
	int (*collect)(struct rk_mpp_hw *hw, struct rk_mpp_job *job, u32 status,
		       bool *stop);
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
 * @lock: lock the engine that @hw belongs to and return it, or NULL if there is
 *	  none.  Taken before the run_lock of a core.
 * @unlock: undo @lock
 * @handle_irq: threaded half of the interrupt of @hw.  Which job it is about, only
 *		the engine knows.
 * @stop: stop @group to end @job.  It may find that the job is finished, and then
 *	  sets the result in @end.  Returns 0 or an error.  The run_lock of the
 *	  job's core is held as well.
 * @ended: @ret says how ending the job of @hw went.  If @stop was called for it,
 *	   get the engine going again, or end what else it was working on.
 *
 * Only a decoder whose coordinator schedules the frames by itself (hard CCU)
 * has these; rk_mpp_hw.group_ops is NULL for every other core.
 */
struct rk_mpp_group_ops {
	bool (*can_serve)(struct rk_mpp_hw *hw);
	struct rk_mpp_hw *(*fault_owner)(struct rk_mpp_hw *source,
					 struct list_head *fault_hws,
					 u32 *descriptor);
	struct rk_mpp_hw *(*lock)(struct rk_mpp_hw *hw);
	void (*unlock)(struct rk_mpp_hw *group);
	void (*handle_irq)(struct rk_mpp_hw *hw);
	int (*stop)(struct rk_mpp_hw *group, struct rk_mpp_job *job,
		    struct rk_mpp_end *end);
	void (*ended)(struct rk_mpp_hw *group, struct rk_mpp_hw *hw,
		      const struct rk_mpp_end *end, int ret);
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
 * @pair_lock: an encoder core that can work on a frame together with its
 *	       sibling: srv->rkvenc_dchs_lifecycle_lock, taken inside @run_lock.
 *	       NULL for every other core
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
 * @ccu_recovery_lock: of a decoder's coordinator; taken before a core's
 *		       run_lock.  Under hard CCU it is held to start and to stop
 *		       the chain.  Under soft CCU nothing may rely on it.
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

	struct mutex run_lock; /* start and end of a job */
	struct mutex *pair_lock;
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

	struct mutex ccu_recovery_lock; /* all cores of this coordinator */
};

/**
 * struct rk_mpp_service - the driver as a whole; there is one
 * @miscdev: /dev/mpp_service
 * @debugfs_root: debugfs directory
 * @procfs_root: procfs directory
 * @hw_lock: guards which cores are online and everything down to
 *	     @core_select_seq
 * @hw_list: all cores and coordinators
 * @hw_support: one bit for each client type that a core serves
 * @bound_hw_count: how many devices are bound
 * @core_select_seq: where the search for an idle core starts, so that equal
 *		     cores take turns
 * @reset_lock: held around every move of a reset line, so that nothing ends the
 *		reset pulse of a core early.  Innermost of the mutexes.
 * @dma_group_lock: guards @dma_groups and @dma_group_seq
 * @dma_groups: cores that share an IOMMU domain
 * @dma_group_seq: number of the last group.  Numbers are never used again, so an
 *		   address that was mapped for a group that is gone is recognized.
 * @fault_lock: guards @fault_hws.  Interrupt handlers take it.
 * @fault_hws: the cores that an IOMMU fault can hit
 * @sched_lock: guards @queued_jobs and @sched_scan_stamp
 * @queued_jobs: jobs that wait for a core, oldest first
 * @sched_scan_stamp: number of the last search in @queued_jobs, see
 *		      session->sched_defer_stamp
 * @sched_work: starts queued jobs
 * @rkvenc_dchs_lifecycle_lock: held from giving an encoder job its channel until
 *				the job runs, and to end, reset or power off a
 *				core that uses one; taken after run_lock
 * @rkvenc_dchs_lock: guards @rkvenc_dchs
 * @rkvenc_dchs: the channels between the two encoder cores
 * @counters: what debugfs shows
 * @next_session_id: number of the last session
 * @debug_ready: events are recorded
 * @debug_lock: guards the events.  Hard interrupt handlers take it, so it is
 *		raw, and nothing but copying one entry may happen under it.
 * @debug_events: the last events, as a ring
 * @debug_event_next_seq: number of the last event
 * @debug_event_head: where the next one goes
 * @debug_event_count: how many there are
 * @debug_trace_mask: kinds of events that are also logged
 */
struct rk_mpp_service {
	struct miscdevice miscdev;
	struct dentry *debugfs_root;
	struct proc_dir_entry *procfs_root;

	/* Which cores there are. */
	struct mutex hw_lock;
	struct list_head hw_list;
	u32 hw_support;
	u32 bound_hw_count;
	u32 core_select_seq;

	struct mutex reset_lock; /* the reset lines of all of them */

	/* How they reach memory. */
	struct mutex dma_group_lock;
	struct list_head dma_groups;
	u64 dma_group_seq;
	spinlock_t fault_lock; /* fault_hws */
	struct list_head fault_hws;

	/* Jobs that are not on a core. */
	struct mutex sched_lock;
	struct list_head queued_jobs;
	u64 sched_scan_stamp;
	struct work_struct sched_work;

	/* Encoder jobs that hand rows to each other. */
	struct mutex rkvenc_dchs_lifecycle_lock; /* order of the two cores */
	spinlock_t rkvenc_dchs_lock; /* rkvenc_dchs */
	struct rk_mpp_rkvenc_dchs_entry rkvenc_dchs[RK_MPP_RKVENC_MAX_DCHS_CORES];

	/* For people. */
	struct rk_mpp_counters counters;
	atomic_t next_session_id;
	bool debug_ready;
	raw_spinlock_t debug_lock;
	struct rk_mpp_debug_event *debug_events;
	u64 debug_event_next_seq;
	u32 debug_event_head;
	u32 debug_event_count;
	u32 debug_trace_mask;
};

static inline bool rk_mpp_hw_usable(const struct rk_mpp_hw *hw)
{
	return READ_ONCE(hw->admit.online) && !READ_ONCE(hw->admit.failed);
}

#endif /* __MPP_H__ */
