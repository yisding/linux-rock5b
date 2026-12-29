/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __RGA_DRV_H__
#define __RGA_DRV_H__

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/atomic.h>
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/cache.h>
#include <linux/clk.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dma-fence.h>
#include <linux/dma-buf.h>
#include <linux/dma-map-ops.h>
#include <linux/dma-mapping.h>
#include <linux/fdtable.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/highmem.h>
#include <linux/idr.h>
#include <linux/io.h>
#include <linux/iommu.h>
#include <linux/interrupt.h>
#include <linux/iova.h>
#include <linux/jiffies.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/log2.h>
#include <linux/math64.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/overflow.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/refcount.h>
#include <linux/reset.h>
#include <linux/scatterlist.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/stddef.h>
#include <linux/sync_file.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <soc/rockchip/rockchip_iommu.h>
#ifndef kzalloc_obj
#define kzalloc_obj(obj, flags)	kzalloc(sizeof(obj), flags)
#endif

#include "rga_uapi.h"
#include "rga_debugfs.h"
#include "rga_image.h"
#include "rga_mem.h"
#include "rga2.h"
#include "rga3.h"

#define RK_RGA_RESET_TIMEOUT_US		1000
#define RK_RGA_SCHED_PRIORITY_MAX	6
#define RK_RGA_MMU_SRC0		BIT(8)
#define RK_RGA_MMU_SRC1		BIT(9)
#define RK_RGA_MMU_DST		BIT(10)
#define RK_RGA_MMU_ELSE		BIT(11)
#define RK_RGA_RELEASE_FENCE_ABORT_ERR	(-EFAULT)
#define DRIVER_VERSION			"1.3.11"

struct rk_rga_acquire_set;

struct rk_rga_fence_waiter {
	struct dma_fence_cb cb;
	struct rk_rga_acquire_set *set;
};

struct rk_rga_acquire_set {
	struct work_struct work;
	struct rk_rga_job *job;
	struct dma_fence **fences;
	struct rk_rga_fence_waiter *waiters;
	atomic_t pending_count;
	atomic_t work_queued;
	u32 count;
	int result;
	bool waiting;
};

struct rk_rga_acquire_fd {
	int fd;
	bool kernel_close;
};

struct rk_rga_task_plan;

enum rk_rga_task_exec_state {
	RK_RGA_TASK_EXEC_UNINSTALLED,
	RK_RGA_TASK_EXEC_SLOTTED,
	RK_RGA_TASK_EXEC_CLAIMED,
	RK_RGA_TASK_EXEC_RETIRED,
	RK_RGA_TASK_EXEC_QUARANTINED,
};

/* What the engine said when its interrupt was read. */
struct rk_rga_irq {
	u32 intr;		/* RK_RGA2_INT or RK_RGA3_INT_RAW */
	u32 hw_status;		/* RK_RGA2_STATUS2 or RK_RGA3_STATUS0 */
	u32 parse_status;	/* RK_RGA2_INTR_STATUS2 */
	bool done;
	bool progress;		/* RGA2: a line count was reached */
	int error;		/* 0, or the errno the job ends with */
};

struct rk_rga_task_exec {
	struct list_head job_link;
	struct rk_rga_job *job;
	struct rk_rga_hw *hw;
	struct rk_rga_job_mapping *mappings;
	struct rk_rga2_mmu_table *rga2_mmu;
	struct rk_rga_hw *cmd_hw;
	struct rk_rga_task_plan *plan;
	struct device *cmd_dev;
	void *cmd_vaddr;
	dma_addr_t cmd_dma;
	size_t cmd_size;
	refcount_t refs;
	u64 generation;
	u64 hw_start_ns;
	u32 task_index;
	u32 mapping_count;
	struct rk_rga_irq irq;	/* the first error, or the last DONE */
	enum rk_rga_task_exec_state state;
	bool irq_seen;
	bool iommu_fault_seen;
	bool iommu_fault_work_pending;
	bool userptr_device_owned;
	bool power_owned;
};

struct rk_rga_task_exec_ref {
	struct rk_rga_task_exec *exec;
	u64 generation;
};

struct rk_rga_job {
	struct list_head node;
	struct list_head session_node;
	struct list_head executions;
	struct rk_rga_task_exec exec_storage;
	struct rk_rga_task_exec *current_exec;
	struct rk_rga_session *session;
	struct rk_rga_service *rga;
	struct rk_rga_acquire_set acquires;
	refcount_t refs;
	struct rga_req *tasks;
	struct rk_rga_task_imports *task_imports;
	struct rk_rga_import **imports;
	u32 *gauss_coeffs;
	struct dma_fence *release_fence;
	wait_queue_head_t wait;
	u32 task_count;
	u32 current_task;
	u32 import_count;
	u64 total_hw_elapsed_ns;
	__u32 sync_mode;
	u8 priority;
	int result;
	bool done;
};

static inline struct rk_rga_task_exec *
rk_rga_job_current_exec(const struct rk_rga_job *job)
{
	return READ_ONCE(job->current_exec);
}

static inline struct rk_rga_hw *rk_rga_job_hw(const struct rk_rga_job *job)
{
	struct rk_rga_task_exec *exec = rk_rga_job_current_exec(job);

	return exec ? exec->hw : NULL;
}

struct rk_rga_hw {
	struct list_head node;
	struct list_head fault_node;
	struct device *dev;
	struct rk_rga_service *rga;
	struct device_node *iommu_node;
	struct iommu_domain *iommu_domain;
	void __iomem *regs;
	/* RGA2 only: RK_RGA2_MMU_SINK_PAGES poisoned pages behind table guards */
	void *rga2_mmu_sink;
	dma_addr_t rga2_mmu_sink_dma;
	struct clk_bulk_data *clks;
	struct reset_control *resets;
	int num_clks;
	int irq;
	int index;
	const struct rk_rga_engine *engine;
	struct rga_version_t version;
	u32 core_mask;
	refcount_t refs;
	wait_queue_head_t idle;
	spinlock_t job_lock;
	struct mutex run_lock; /* serializes start, timeout, IRQ, and remove */
	struct delayed_work timeout_work;
	struct work_struct iommu_fault_work;
	struct list_head iommu_fault_events;
	struct list_head job_queue;
	struct rk_rga_task_exec_ref active_ref;
	struct rk_rga_task_exec_ref irq_ref;
	struct rk_rga_task_exec_ref timeout_ref;
	u64 activation_generation_seq;
	atomic_t irq_disable_depth;
	u32 queued_jobs;
	/* job_lock-held count of clock-live power holders; gates IRQ MMIO */
	unsigned int regs_live_count;
	bool iommu_fault_handler_registered;
	bool irq_registered;
	bool recovery_failed;
	bool removing;
	bool suspended;
	bool resume_failed;
	bool suspend_fault_handler_unregistered;
	bool suspend_irq_disabled;
};

struct rk_rga_session {
	struct mutex lock;
	spinlock_t job_lock;
	wait_queue_head_t job_wait;
	struct idr imports;
	struct idr requests;
	struct rk_rga_service *rga;
	struct list_head service_node;
	struct list_head jobs;
	u32 dispatching_jobs;
	bool closing;
};

struct rk_rga_service {
	struct miscdevice miscdev;
	struct dentry *debugfs_root;
	struct mutex hw_lock;
	struct mutex session_lock;
	spinlock_t fault_lock; /* protects fault_hws in fault handler context */
	struct list_head hw_list;
	struct list_head sessions;
	struct list_head fault_hws;
	struct rk_rga_debug_event *debug_events;
	raw_spinlock_t debug_lock; /* debug_events ring, taken in IRQ context */
	u64 debug_event_next_seq;
	u32 debug_event_head;
	u32 debug_event_count;
	u32 debug_trace_mask;
	u32 hw_count;
	u32 core_select_seq;
	spinlock_t fence_lock;
	atomic_t ioctl_count;
	atomic_t import_count;
	atomic_long_t pinned_userptr_pages;
	atomic_t prepared_job_count;
	atomic_t release_fence_count;
	atomic_t completed_job_count;
	atomic_t scheduled_job_count;
	atomic_t scheduled_core_count[RK_RGA_CORE_COUNTER_COUNT];
	atomic_t dispatched_job_count;
	atomic_t dispatched_core_count[RK_RGA_CORE_COUNTER_COUNT];
	atomic_t started_job_count;
	atomic_t started_core_count[RK_RGA_CORE_COUNTER_COUNT];
	atomic64_t hw_total_ns;
	atomic64_t hw_max_ns;
	atomic64_t hw_total_core_ns[RK_RGA_CORE_COUNTER_COUNT];
	atomic64_t hw_max_core_ns[RK_RGA_CORE_COUNTER_COUNT];
	atomic_t cmd_alloc_count;
	atomic_t power_cycle_count;
	atomic_t irq_count;
	atomic_t irq_thread_count;
	atomic_t irq_error_count;
	atomic_t irq_spurious_count;
	atomic_t rga2_config_error_count;
	atomic_t rga2_mmu_sink_hit_count;
	atomic_t misaligned_base_reject_count;
	atomic_t rga2_last_config_intr;
	atomic_t rga2_last_parse_status;
	atomic_t timeout_count;
	atomic_t iommu_fault_count;
	atomic_t iommu_refresh_count;
	atomic_t recovery_failure_count;
	atomic_t unsupported_count;
	atomic_t route_b_attempt_count;
	atomic_t route_b_ok_count;
	atomic_t route_b_active_count;
	atomic_t dmabuf_rga2_map_failure_count;
	atomic_t dmabuf_rga2_reroute_count;
	atomic_t userptr_rga2_map_attempt_count;
	atomic_t userptr_rga2_map_failure_count;
	atomic_t userptr_rga2_mmu_mapping_count;
	atomic_t userptr_rga2_mmu_prepare_failure_count;
	atomic_t shadow_head_active_count;
	atomic_t shadow_tail_active_count;
	atomic_t shadow_setup_failure_count;
	atomic64_t shadow_copy_to_bytes;
	atomic64_t shadow_copy_from_bytes;
	bool route_b_force_remap;
};

enum rk_rga_retire_disposition {
	RK_RGA_RETIRE_DESTROYED,
	RK_RGA_RETIRE_QUARANTINED,
};

struct rk_rga_retirement {
	struct rk_rga_job *job;
	int result;
	enum rk_rga_retire_disposition disposition;
};

static inline u32 rk_rga_read(struct rk_rga_hw *hw, u32 offset)
{
	return readl(hw->regs + offset);
}

static inline void rk_rga_write(struct rk_rga_hw *hw, u32 value, u32 offset)
{
	writel(value, hw->regs + offset);
}

union rk_rga_task_profile {
	struct rk_rga3_bitblt_profile rga3_bitblt;
	struct rk_rga2_bitblt_profile rga2_bitblt;
	struct rk_rga2_fill_profile rga2_fill;
	struct rk_rga2_palette_profile rga2_palette;
};

/*
 * Immutable semantic command plan.  The userspace ABI request remains the
 * parser/validator input; emitters consume only this normalized, execution-
 * owned representation and the backend profile selected during planning.
 */
struct rk_rga_task_plan {
	struct rga_req req;
	union rk_rga_task_profile profile;
};

/**
 * struct rk_rga_engine - one kind of RGA hardware
 * @name: for log lines
 * @core_slots: the public core bits (RK_RGA_CORE_*) that cores of this kind get
 * @version_major: with @version_minor and @version_revision, the only hardware
 *	version the driver was written and tested for
 * @version_minor: see @version_major
 * @version_revision: see @version_major
 * @min_reg_size: bytes of the register window that the driver uses
 * @cmd_size: bytes of the command words of one task
 * @dma_mask: what the engine can address.  Command words, page tables and the
 *	IOVAs of RGA3's IOMMU stay below 4 GiB on both.
 * @base_align: what the start of every mapped plane must be a multiple of
 * @irq_flags: how the interrupt line is requested
 * @scattered: the engine has its own MMU, so it can use a DMA mapping with gaps
 *
 * @init: probe, after the first reset and before the core is in the list
 * @read_version: fill in the numbers, return the register they came from
 * @validate: can the engine run this request?  Fills in its profile.
 * @check_bases: are the final plane addresses aligned for their format?
 * @finish_plan: last changes to a plan whose addresses are known
 * @emit: write the command words; they are zero before
 * @map_image: make a mapped image reachable, and fix its plane addresses
 * @unmap: undo every @map_image of a run, before its DMA mappings go
 * @pre_start: what the engine needs before every start.  May fail.
 * @start: program the registers of a run, the doorbell last
 * @soft_reset: stop whatever runs.  Fails if the engine does not confirm it.
 * @report_error: log and count the details of a failed run
 * @read_irq: read the interrupt register and say what it means
 * @read_status: read the registers that explain it
 * @clear_irq: acknowledge every interrupt
 * @ack_progress: acknowledge @progress only; the engine is still running
 *
 * A hook is NULL where the hardware has no such step.  Only RGA2 has
 * @check_bases, @map_image, @unmap, @pre_start, @report_error and
 * @ack_progress; only RGA3 has @finish_plan.
 *
 * hw->run_lock is held from @emit to @report_error, hw->job_lock from
 * @read_irq on.  The registers are live from @map_image on.
 */
struct rk_rga_engine {
	const char *name;
	u32 core_slots;
	u32 version_major;
	u32 version_minor;
	u32 version_revision;
	u32 min_reg_size;
	u32 cmd_size;
	u64 dma_mask;
	u32 base_align;
	unsigned long irq_flags;
	bool scattered;

	int (*init)(struct rk_rga_hw *hw);
	u32 (*read_version)(struct rk_rga_hw *hw, struct rga_version_t *version);
	int (*validate)(const struct rga_req *task,
			union rk_rga_task_profile *profile);
	int (*check_bases)(const struct rga_img_info_t *img, bool write);
	void (*finish_plan)(struct rk_rga_task_plan *plan);
	void (*emit)(struct rk_rga_job *job, const struct rk_rga_task_plan *plan);
	int (*map_image)(struct rk_rga_job *job, struct rga_img_info_t *img,
			 const struct rk_rga_img_imports *imports,
			 const struct rk_rga_img_layout *layout,
			 struct rk_rga_hw *hw, enum rk_rga2_mmu_channel channel);
	void (*unmap)(struct rk_rga_hw *hw, struct rk_rga_task_exec *exec);
	int (*pre_start)(struct rk_rga_hw *hw);
	void (*start)(struct rk_rga_hw *hw, const struct rk_rga_task_exec *exec);
	int (*soft_reset)(struct rk_rga_hw *hw);
	void (*report_error)(struct rk_rga_hw *hw, const struct rk_rga_irq *irq);
	void (*read_irq)(struct rk_rga_hw *hw, struct rk_rga_irq *irq);
	void (*read_status)(struct rk_rga_hw *hw, struct rk_rga_irq *irq);
	void (*clear_irq)(struct rk_rga_hw *hw);
	void (*ack_progress)(struct rk_rga_hw *hw);
};

static inline void rk_rga_cmd_write(struct rk_rga_job *job, u32 offset, u32 value)
{
	struct rk_rga_task_exec *exec = rk_rga_job_current_exec(job);
	u32 *cmd = exec->cmd_vaddr;

	cmd[offset / sizeof(*cmd)] = value;
}

void rk_rga_job_init_first_exec(struct rk_rga_job *job);
struct rk_rga_task_exec *
rk_rga_task_exec_alloc_successor(struct rk_rga_job *job, u32 task_index);
const struct rga_req *
rk_rga_job_validation_task(const struct rk_rga_job *job, u32 task_index,
			   struct rga_req *validation_task);
struct rk_rga_job *
rk_rga_hw_active_job_locked(const struct rk_rga_hw *hw);
bool rk_rga_hw_install_active_locked(struct rk_rga_hw *hw,
				     struct rk_rga_task_exec *exec);
struct rk_rga_task_exec *
rk_rga_hw_take_active_locked(struct rk_rga_hw *hw,
			     struct rk_rga_task_exec_ref *claim);
struct rk_rga_task_exec *
rk_rga_hw_take_active_if_locked(struct rk_rga_hw *hw,
				struct rk_rga_task_exec *match,
				struct rk_rga_task_exec_ref *claim);
extern struct rk_rga_service rk_rga;
void rk_rga_job_record_hw_stats(struct rk_rga_job *job);
void rk_rga_fence_signal(struct dma_fence *fence, int result);
int rk_rga_fence_create_fd(struct dma_fence *fence,
			   struct sync_file **sync_file_out);
void rk_rga_fence_install_fd(int fd, struct sync_file *sync_file);
void rk_rga_fence_abort_fd(int fd, struct sync_file *sync_file);
void rk_rga_hw_put(struct rk_rga_hw *hw);
bool rk_rga_hw_unreferenced(struct rk_rga_hw *hw);
int rk_rga_hw_power_on_internal(struct rk_rga_hw *hw, bool count_cycle);
int rk_rga_hw_power_on(struct rk_rga_hw *hw);
void rk_rga_hw_power_off(struct rk_rga_hw *hw);
int rk_rga_hw_reset_controls(struct rk_rga_hw *hw);
bool rk_rga_hw_disable_irq(struct rk_rga_hw *hw);
void rk_rga_hw_quarantine_irq(struct rk_rga_hw *hw);
void rk_rga_hw_enable_irq(struct rk_rga_hw *hw, bool disabled);
void rk_rga_hw_restore_irq_depth(struct rk_rga_hw *hw);
bool rk_rga_hw_accepting_jobs(const struct rk_rga_hw *hw);
u32 rk_rga_available_core_mask(struct rk_rga_service *rga);
void rk_rga_put_fence_array(struct dma_fence **fences, u32 fence_count);
void rk_rga_close_kernel_acquire_fds(const struct rk_rga_acquire_fd *fds,
				     u32 fd_count);
int rk_rga_job_get_fence_fd(struct rk_rga_job *job, int fd,
			    bool kernel_close,
			    struct rk_rga_acquire_fd *fds, u32 *fd_count);
bool rk_rga_job_cancel_acquire_callbacks(struct rk_rga_job *job);
bool rk_rga_task_exec_retire_engine(
	struct rk_rga_hw *hw, struct rk_rga_task_exec_ref *claim, int result,
	bool dma_stopped, struct rk_rga_retirement *retirement);
void rk_rga_job_get(struct rk_rga_job *job);
void rk_rga_job_put(struct rk_rga_job *job);
bool rk_rga_session_begin_job_dispatch(struct rk_rga_session *session);
void rk_rga_session_end_job_dispatch(struct rk_rga_session *session);
void rk_rga_session_mark_closing(struct rk_rga_session *session);
bool rk_rga_session_dispatches_idle(struct rk_rga_session *session);
struct rk_rga_job *
rk_rga_job_create(struct rk_rga_session *session,
		  const struct rga_user_request *request, struct rga_req *tasks,
		  bool consume);
int rk_rga_job_acquire_status(struct rk_rga_job *job, bool *pending);
void rk_rga_session_abort_pending_acquire_jobs(
	struct rk_rga_session *session, u32 available_core_mask, int result);
void
rk_rga_abort_incompatible_pending_acquire_jobs(struct rk_rga_service *rga,
						int result);
int rk_rga_job_prepare_release_fence(struct rk_rga_job *job);
void rk_rga_job_complete(struct rk_rga_job *job, int result);
void rk_rga_job_complete_queued(struct rk_rga_job *job, int result);
int rk_rga_job_replace_exec(struct rk_rga_job *job, u32 task_index);
int rk_rga_job_advance_task(struct rk_rga_job *job, int result);
void rk_rga_job_release_hw(struct rk_rga_job *job);
void rk_rga_hw_mark_recovery_failed(struct rk_rga_hw *hw, int error);
int rk_rga_hw_reset_for_recovery(struct rk_rga_hw *hw);
void rk_rga_hw_cancel_timeout(struct rk_rga_hw *hw);
void rk_rga_hw_cancel_timeout_sync(struct rk_rga_hw *hw);
u32 rk_rga_find_free_core_mask(struct list_head *hw_list,
			       const struct rk_rga_engine *engine);
int rk_rga_job_validate_tasks(struct rk_rga_job *job);
int rk_rga_backend_start(struct rk_rga_hw *hw, struct rk_rga_job *job);
irqreturn_t rk_rga_irq_handler(int irq, void *data);
irqreturn_t rk_rga_irq_thread(int irq, void *data);
bool rk_rga_hw_mark_iommu_fault(struct rk_rga_hw *hw);
void rk_rga_hw_timeout_work(struct work_struct *work);
void rk_rga_hw_iommu_fault_work(struct work_struct *work);
void rk_rga_hw_dispatch(struct rk_rga_hw *hw);
int rk_rga_job_queue_ref(struct rk_rga_job *job, bool take_ref);
int rk_rga_job_queue(struct rk_rga_job *job);
void rk_rga_hw_abort_queued_jobs(struct rk_rga_hw *hw, int result);
void rk_rga_hw_fail_resume(struct rk_rga_hw *hw);
int rk_rga_hw_abort_jobs(struct rk_rga_hw *hw, int result);
void rk_rga_session_abort_hw_jobs(struct rk_rga_session *session,
				  int result);
void rk_rga_job_acquire_work(struct work_struct *work);
int rk_rga_job_queue_after_acquires(struct rk_rga_job *job);
int rk_rga_job_submit(struct rk_rga_session *session,
		      struct rk_rga_job *job, __s32 __user *release_fd);
bool rk_rga_session_jobs_empty(struct rk_rga_session *session);
extern const struct file_operations rk_rga_fops;

#if IS_ENABLED(CONFIG_KUNIT)
bool
rk_rga_task_exec_ref_empty(const struct rk_rga_task_exec_ref *ref);
bool rk_rga_task_exec_ref_get(struct rk_rga_task_exec_ref *ref,
			      struct rk_rga_task_exec *exec);
bool
rk_rga_task_exec_ref_clone(struct rk_rga_task_exec_ref *dst,
			   const struct rk_rga_task_exec_ref *src);
bool rk_rga_task_exec_ref_put(struct rk_rga_task_exec_ref *ref);
bool rk_rga_task_exec_retire(struct rk_rga_task_exec *exec);
void rk_rga_service_state_init(struct rk_rga_service *rga);
void rk_rga_session_init(struct rk_rga_session *session,
			 struct rk_rga_service *rga);
void rk_rga_session_link(struct rk_rga_session *session);
void rk_rga_session_unlink(struct rk_rga_session *session);
extern const struct dma_fence_ops rk_rga_fence_ops;
int rk_rga_hw_read_version(struct rk_rga_hw *hw, u32 *raw_version);
bool rk_rga_job_release_exec_storage(struct rk_rga_job *job);
void rk_rga_job_free(struct rk_rga_job *job);
int rk_rga_session_track_job(struct rk_rga_session *session,
			     struct rk_rga_job *job);
void rk_rga_job_init(struct rk_rga_job *job);
void rk_rga_job_abort_pending_acquire(struct rk_rga_job *job,
				      int result);
bool rk_rga_job_can_finish_on(const struct rk_rga_job *job,
			      u32 available_core_mask);
void rk_rga_job_acquire_cb(struct dma_fence *fence,
			   struct dma_fence_cb *cb);
void
rk_rga_job_publish_armed_acquire_callbacks(struct rk_rga_job *job);
int rk_rga_job_arm_acquire_callbacks(struct rk_rga_job *job);
int rk_rga_hw_refresh_iommu(struct rk_rga_hw *hw);
void rk_rga_hw_restore_iommu_after_reset(struct rk_rga_hw *hw);
int
rk_rga_task_exec_terminal_result(const struct rk_rga_task_exec *exec,
				 int result);
irqreturn_t rk_rga_hw_irq(struct rk_rga_hw *hw, struct rk_rga_task_exec *exec);
int rk_rga_task_plan_build(struct rk_rga_job *job,
			   const struct rk_rga_engine *engine);
void rk_rga_job_emit_cmd(struct rk_rga_job *job,
			 const struct rk_rga_engine *engine);
void rk_rga_task_exec_forget_irq(struct rk_rga_hw *hw,
				 struct rk_rga_task_exec *exec);
int rk_rga_hw_schedule_timeout(struct rk_rga_hw *hw,
			       struct rk_rga_task_exec *exec);
int rk_rga_task_exec_go(struct rk_rga_hw *hw, struct rk_rga_task_exec *exec);
struct rk_rga_hw *
rk_rga_find_best_hw(struct list_head *hw_list, u32 core_mask, u32 rr_start);
int rk_rga_task_find_cores(struct rk_rga_job *job, u32 task_index,
			   u32 *core_mask);
bool
rk_rga_hw_iommu_fault_matches_locked(
	struct rk_rga_hw *hw, const struct rk_rga_task_exec_ref *fault);
bool
rk_rga_hw_take_iommu_fault_ref(struct rk_rga_hw *hw,
			       struct rk_rga_task_exec_ref *fault);
struct rk_rga_hw *
rk_rga_iommu_find_fault_hw(struct list_head *fault_hws,
			   struct iommu_domain *domain,
			   struct device *iommu_dev);
void rk_rga_hw_enqueue_job_locked(struct rk_rga_hw *hw,
				  struct rk_rga_job *job);
int rk_rga_job_queue_on_hw(struct rk_rga_job *job, struct rk_rga_hw *hw,
			   bool take_ref);
bool rk_rga_hw_abort_session_jobs(struct rk_rga_hw *hw,
				  struct rk_rga_session *session,
				  int result, int *stop_ret);
int rk_rga_import_one(struct rk_rga_session *session,
		      struct rga_external_buffer *buffer,
		      struct rk_rga_import **import_out);
long rk_rga_ioctl_import_buffer(unsigned long arg,
				struct rk_rga_session *session);
long rk_rga_ioctl_release_buffer(unsigned long arg,
				 struct rk_rga_session *session);
long rk_rga_ioctl_request_create(unsigned long arg,
				 struct rk_rga_session *session);
int rk_rga_request_check(const struct rga_user_request *user);
long rk_rga_ioctl_request_submit(unsigned long arg,
				 struct rk_rga_session *session,
				 bool run);
long rk_rga_ioctl_request_cancel(unsigned long arg,
				 struct rk_rga_session *session);
long rk_rga_ioctl_get_version(struct rk_rga_service *rga,
			       unsigned long arg);
long rk_rga_ioctl_get_rga2_version(struct rk_rga_service *rga,
				    unsigned long arg);
long rk_rga_ioctl_get_hw_versions(struct rk_rga_service *rga,
				   unsigned long arg);
long rk_rga_ioctl_get_driver_version(unsigned long arg);
long rk_rga_ioctl_blit(unsigned long arg, struct rk_rga_session *session,
		       __u32 sync_mode);
long rk_rga_ioctl(struct file *file, unsigned int cmd, unsigned long arg);
void rk_rga_hw_state_init(struct rk_rga_hw *hw);
int rk_rga_release(struct inode *inode, struct file *file);
#endif

#endif /* __RGA_DRV_H__ */
