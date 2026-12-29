// SPDX-License-Identifier: GPL-2.0-only
#include "rga_drv.h"

const char *rk_rga_debug_event_name(enum rk_rga_debug_event_type type)
{
	switch (type) {
	case RK_RGA_DEBUG_REJECT_VALIDATE:
		return "reject-validate";
	case RK_RGA_DEBUG_REJECT_CONFIG:
		return "reject-config";
	case RK_RGA_DEBUG_REJECT_SUBMIT:
		return "reject-submit";
	case RK_RGA_DEBUG_JOB_FAIL:
		return "job-fail";
	case RK_RGA_DEBUG_JOB_REROUTE:
		return "job-reroute";
	default:
		return "unknown";
	}
}

static u32 rk_rga_debug_event_trace_bit(enum rk_rga_debug_event_type type)
{
	return type == RK_RGA_DEBUG_JOB_FAIL ||
	       type == RK_RGA_DEBUG_JOB_REROUTE ? RK_RGA_DEBUG_TRACE_JOB :
						  RK_RGA_DEBUG_TRACE_REJECT;
}

void rk_rga_debug_record(struct rk_rga_service *rga,
			 enum rk_rga_debug_event_type type,
			 struct rk_rga_job *job, u32 task_index,
			 int result, int rga3_result, int rga2_result)
{
	struct rk_rga_debug_event event = {};
	unsigned long flags;

	if (!rga || !rga->debug_events)
		return;
	if (!(READ_ONCE(rga->debug_trace_mask) &
	      rk_rga_debug_event_trace_bit(type)))
		return;

	event.timestamp_ns = ktime_get_ns();
	event.type = type;
	event.result = result;
	event.rga3_result = rga3_result;
	event.rga2_result = rga2_result;
	event.task_index = task_index;
	if (job) {
		event.job = job;
		event.session = READ_ONCE(job->session);
		if (task_index < job->task_count && job->tasks)
			event.render_mode = job->tasks[task_index].render_mode;
		if (rk_rga_job_hw(job))
			strscpy(event.hw_name, dev_name(rk_rga_job_hw(job)->dev),
				sizeof(event.hw_name));
	}

	raw_spin_lock_irqsave(&rga->debug_lock, flags);
	event.seq = ++rga->debug_event_next_seq;
	rga->debug_events[rga->debug_event_head] = event;
	rga->debug_event_head = (rga->debug_event_head + 1) %
				RK_RGA_DEBUG_EVENT_COUNT;
	if (rga->debug_event_count < RK_RGA_DEBUG_EVENT_COUNT)
		rga->debug_event_count++;
	raw_spin_unlock_irqrestore(&rga->debug_lock, flags);
}

void rk_rga_count_core(atomic_t counters[RK_RGA_CORE_COUNTER_COUNT],
		       const struct rk_rga_hw *hw)
{
	atomic_inc(&counters[hw->index]);
}

void rk_rga_atomic64_max(atomic64_t *counter, u64 value)
{
	s64 old = atomic64_read(counter);

	while ((u64)old < value) {
		s64 prev = atomic64_cmpxchg(counter, old, value);

		if (prev == old)
			break;
		old = prev;
	}
}

static int rk_rga_debugfs_atomic64_get(void *data, u64 *val)
{
	*val = atomic64_read(data);
	return 0;
}

DEFINE_DEBUGFS_ATTRIBUTE(rk_rga_debugfs_atomic64_fops,
			 rk_rga_debugfs_atomic64_get, NULL, "%llu\n");

void rk_rga_debugfs_create_atomic64(const char *name, atomic64_t *value)
{
	debugfs_create_file(name, 0444, rk_rga.debugfs_root, value,
			    &rk_rga_debugfs_atomic64_fops);
}

void rk_rga_count_core_ns(atomic64_t counters[RK_RGA_CORE_COUNTER_COUNT],
			  const struct rk_rga_hw *hw, u64 value,
			  bool max)
{
	if (max)
		rk_rga_atomic64_max(&counters[hw->index], value);
	else
		atomic64_add(value, &counters[hw->index]);
}

void
rk_rga_debugfs_create_core_counts(const char *prefix,
				  atomic_t counters[RK_RGA_CORE_COUNTER_COUNT])
{
	static const char * const core_names[RK_RGA_CORE_COUNTER_COUNT] = {
		"rga3_core0",
		"rga3_core1",
		"rga2_core0",
		"rga2_core1",
	};
	char name[48];

	for (u32 i = 0; i < ARRAY_SIZE(core_names); i++) {
		snprintf(name, sizeof(name), "%s_%s_count", prefix,
			 core_names[i]);
		debugfs_create_atomic_t(name, 0444, rk_rga.debugfs_root,
					&counters[i]);
	}
}

void
rk_rga_debugfs_create_core_times(const char *prefix,
				 atomic64_t counters[RK_RGA_CORE_COUNTER_COUNT])
{
	static const char * const core_names[RK_RGA_CORE_COUNTER_COUNT] = {
		"rga3_core0",
		"rga3_core1",
		"rga2_core0",
		"rga2_core1",
	};
	char name[48];

	for (u32 i = 0; i < ARRAY_SIZE(core_names); i++) {
		snprintf(name, sizeof(name), "%s_%s", prefix,
			 core_names[i]);
		rk_rga_debugfs_create_atomic64(name, &counters[i]);
	}
}

void rk_rga_debugfs_create_route_b(void)
{
	struct dentry *dir;

	dir = debugfs_create_dir("route_b", rk_rga.debugfs_root);
	debugfs_create_atomic_t("attempt", 0444, dir,
				&rk_rga.route_b_attempt_count);
	debugfs_create_atomic_t("ok", 0444, dir, &rk_rga.route_b_ok_count);
	debugfs_create_atomic_t("active", 0444, dir,
				&rk_rga.route_b_active_count);
	debugfs_create_bool("force_remap", 0600, dir, &rk_rga.route_b_force_remap);
}
