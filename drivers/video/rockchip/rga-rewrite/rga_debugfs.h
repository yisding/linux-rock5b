/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __RGA_DEBUGFS_H__
#define __RGA_DEBUGFS_H__

#include <linux/types.h>

#include "rga_uapi.h"

struct rk_rga_hw;
struct rk_rga_job;
struct rk_rga_service;

/*
 * Rejection diagnostics.
 *
 * RGA has 121 -EINVAL and 221 -EOPNOTSUPP return sites, and
 * rk_rga_ioctl_request_submit() normalizes every failure to -EFAULT for BSP
 * ioctl-wrapper compatibility (ABI.rst). That normalization is
 * deliberate and stays, but it left an operator with an incremented counter
 * and nothing else for ~340 distinct causes -- no dev_dbg anywhere in the
 * driver, no event ring, while the sibling MPP driver has both and the vendor
 * driver at least dumps the failing request.
 *
 * This ring records the real errno before it is flattened, plus the task index
 * and, for the case that matters most, each backend's individual verdict:
 * "no core matched" is otherwise indistinguishable from any other -EFAULT
 * even though it means the two validators disagreed for different reasons.
 */
enum rk_rga_debug_event_type {
	RK_RGA_DEBUG_REJECT_VALIDATE,
	RK_RGA_DEBUG_REJECT_CONFIG,
	RK_RGA_DEBUG_REJECT_SUBMIT,
	RK_RGA_DEBUG_JOB_FAIL,
	RK_RGA_DEBUG_JOB_REROUTE,
};
#define RK_RGA_DEBUG_EVENT_COUNT	256
#define RK_RGA_DEBUG_TRACE_REJECT	BIT(0)
#define RK_RGA_DEBUG_TRACE_JOB		BIT(1)
#define RK_RGA_DEBUG_TRACE_DEFAULT	(RK_RGA_DEBUG_TRACE_REJECT | \
					 RK_RGA_DEBUG_TRACE_JOB)

struct rk_rga_debug_event {
	u64 seq;
	u64 timestamp_ns;
	s32 result;
	s32 rga3_result;
	s32 rga2_result;
	/*
	 * Correlation handles only. Printed with %p, which the kernel hashes,
	 * so a reader can group events by job without the ring leaking kernel
	 * addresses; RGA jobs and sessions carry no id of their own.
	 */
	const void *job;
	const void *session;
	u32 task_index;
	u32 render_mode;
	u8 type;
	char hw_name[20];
};

/*
 * What the driver did since it was loaded, one debugfs file each (see
 * rga_debugfs.c).  Nothing in the driver decides anything by these.  An array
 * has one entry per core, by hw->index.
 */
struct rk_rga_stats {
	atomic_t ioctl_count;
	atomic_t import_count;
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
};

void rk_rga_debug_record(struct rk_rga_service *rga,
			 enum rk_rga_debug_event_type type,
			 struct rk_rga_job *job, u32 task_index,
			 int result, int rga3_result, int rga2_result);
void rk_rga_atomic64_max(atomic64_t *counter, u64 value);
void rk_rga_debugfs_init(struct rk_rga_service *rga);
void rk_rga_debugfs_exit(struct rk_rga_service *rga);

#endif /* __RGA_DEBUGFS_H__ */
