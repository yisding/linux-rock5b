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
 * rk_rga_request_ioctl_ret() normalizes every preparation failure to -EFAULT
 * for BSP ioctl-wrapper compatibility (ABI.rst). That normalization is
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

const char *rk_rga_debug_event_name(enum rk_rga_debug_event_type type);
void rk_rga_debug_record(struct rk_rga_service *rga,
			 enum rk_rga_debug_event_type type,
			 struct rk_rga_job *job, u32 task_index,
			 int result, int rga3_result, int rga2_result);
void rk_rga_count_core(atomic_t counters[RK_RGA_CORE_COUNTER_COUNT],
		       const struct rk_rga_hw *hw);
void rk_rga_atomic64_max(atomic64_t *counter, u64 value);
void rk_rga_debugfs_create_atomic64(const char *name, atomic64_t *value);
void rk_rga_count_core_ns(atomic64_t counters[RK_RGA_CORE_COUNTER_COUNT],
			  const struct rk_rga_hw *hw, u64 value,
			  bool max);
void
rk_rga_debugfs_create_core_counts(const char *prefix,
				  atomic_t counters[RK_RGA_CORE_COUNTER_COUNT]);
void
rk_rga_debugfs_create_core_times(const char *prefix,
				 atomic64_t counters[RK_RGA_CORE_COUNTER_COUNT]);
void rk_rga_debugfs_create_route_b(void);

#endif /* __RGA_DEBUGFS_H__ */
