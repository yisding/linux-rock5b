// SPDX-License-Identifier: GPL-2.0-only
/*
 * /sys/kernel/debug/rk_rga_rewrite: a file per counter, and a ring of the last
 * refused or failed requests with their real errnos.
 *
 * Counters are atomic and need no lock.  debug_lock protects the ring, and lets
 * an event be recorded in any context.
 */

#include "rga_drv.h"

static const char *rk_rga_debug_event_name(enum rk_rga_debug_event_type type)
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
			event.render_mode = job->tasks[task_index].req->render_mode;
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

static int rk_rga_debug_events_show(struct seq_file *sf, void *unused)
{
	struct rk_rga_service *rga = sf->private;
	struct rk_rga_debug_event *snapshot;
	unsigned long flags;
	u32 count;
	u32 head;
	u32 i;

	if (!rga->debug_events)
		return 0;

	/*
	 * Copy under the lock and format outside it: seq_printf() into a
	 * userspace-sized buffer is not something to do with a raw spinlock
	 * held.
	 */
	snapshot = kcalloc(RK_RGA_DEBUG_EVENT_COUNT, sizeof(*snapshot),
			   GFP_KERNEL);
	if (!snapshot)
		return -ENOMEM;

	raw_spin_lock_irqsave(&rga->debug_lock, flags);
	count = rga->debug_event_count;
	head = rga->debug_event_head;
	memcpy(snapshot, rga->debug_events,
	       RK_RGA_DEBUG_EVENT_COUNT * sizeof(*snapshot));
	raw_spin_unlock_irqrestore(&rga->debug_lock, flags);

	seq_puts(sf,
		 "seq\ttime_ns\tevent\tresult\trga3\trga2\ttask\trender\tjob\tsession\thw\n");
	for (i = 0; i < count; i++) {
		u32 idx = (head + RK_RGA_DEBUG_EVENT_COUNT - count + i) %
			  RK_RGA_DEBUG_EVENT_COUNT;
		struct rk_rga_debug_event *e = &snapshot[idx];

		seq_printf(sf,
			   "%llu\t%llu\t%s\t%d\t%d\t%d\t%u\t%u\t%p\t%p\t%s\n",
			   e->seq, e->timestamp_ns,
			   rk_rga_debug_event_name(e->type), e->result,
			   e->rga3_result, e->rga2_result, e->task_index,
			   e->render_mode, e->job, e->session,
			   e->hw_name[0] ? e->hw_name : "-");
	}
	kfree(snapshot);

	return 0;
}

DEFINE_SHOW_ATTRIBUTE(rk_rga_debug_events);

static int rk_rga_debugfs_atomic64_get(void *data, u64 *val)
{
	*val = atomic64_read(data);
	return 0;
}

DEFINE_DEBUGFS_ATTRIBUTE(rk_rga_debugfs_atomic64_fops,
			 rk_rga_debugfs_atomic64_get, NULL, "%llu\n");

struct rk_rga_debugfs_counter {
	const char *name;
	size_t offset;		/* in struct rk_rga_stats */
	bool is_64bit;		/* atomic64_t, else atomic_t */
};

#define RK_RGA_COUNTER_AS(_name, _field) {				\
	.name = _name,							\
	.offset = offsetof(struct rk_rga_stats, _field),		\
	.is_64bit = sizeof_field(struct rk_rga_stats, _field) ==	\
		    sizeof(atomic64_t),					\
}
#define RK_RGA_COUNTER(_field)	RK_RGA_COUNTER_AS(#_field, _field)

/* The cores in the order of hw->index. */
#define RK_RGA_CORE_COUNTERS(_prefix, _suffix, _field)			\
	RK_RGA_COUNTER_AS(_prefix "_rga3_core0" _suffix, _field[0]),	\
	RK_RGA_COUNTER_AS(_prefix "_rga3_core1" _suffix, _field[1]),	\
	RK_RGA_COUNTER_AS(_prefix "_rga2_core0" _suffix, _field[2]),	\
	RK_RGA_COUNTER_AS(_prefix "_rga2_core1" _suffix, _field[3])

static const struct rk_rga_debugfs_counter rk_rga_debugfs_counters[] = {
	RK_RGA_COUNTER(ioctl_count),
	RK_RGA_COUNTER(import_count),
	RK_RGA_COUNTER(prepared_job_count),
	RK_RGA_COUNTER(release_fence_count),
	RK_RGA_COUNTER(completed_job_count),
	RK_RGA_COUNTER(scheduled_job_count),
	RK_RGA_CORE_COUNTERS("scheduled", "_count", scheduled_core_count),
	RK_RGA_COUNTER(dispatched_job_count),
	RK_RGA_CORE_COUNTERS("dispatched", "_count", dispatched_core_count),
	RK_RGA_COUNTER(started_job_count),
	RK_RGA_CORE_COUNTERS("started", "_count", started_core_count),
	RK_RGA_COUNTER(hw_total_ns),
	RK_RGA_CORE_COUNTERS("hw_total_ns", "", hw_total_core_ns),
	RK_RGA_COUNTER(hw_max_ns),
	RK_RGA_CORE_COUNTERS("hw_max_ns", "", hw_max_core_ns),
	RK_RGA_COUNTER(cmd_alloc_count),
	RK_RGA_COUNTER(power_cycle_count),
	RK_RGA_COUNTER(irq_count),
	RK_RGA_COUNTER(irq_thread_count),
	RK_RGA_COUNTER(irq_error_count),
	RK_RGA_COUNTER(irq_spurious_count),
	RK_RGA_COUNTER(misaligned_base_reject_count),
	RK_RGA_COUNTER(rga2_mmu_sink_hit_count),
	RK_RGA_COUNTER(rga2_config_error_count),
	RK_RGA_COUNTER(rga2_last_config_intr),
	RK_RGA_COUNTER(rga2_last_parse_status),
	RK_RGA_COUNTER(timeout_count),
	RK_RGA_COUNTER(iommu_fault_count),
	RK_RGA_COUNTER(iommu_refresh_count),
	RK_RGA_COUNTER(recovery_failure_count),
	RK_RGA_COUNTER(dmabuf_rga2_map_failure_count),
	RK_RGA_COUNTER(dmabuf_rga2_reroute_count),
	RK_RGA_COUNTER(stage_count),
	RK_RGA_COUNTER(stage_failure_count),
	RK_RGA_COUNTER(stage_active_count),
	RK_RGA_COUNTER(stage_copy_to_bytes),
	RK_RGA_COUNTER(stage_copy_from_bytes),
	RK_RGA_COUNTER(userptr_rga2_map_attempt_count),
	RK_RGA_COUNTER(userptr_rga2_map_failure_count),
	RK_RGA_COUNTER(userptr_rga2_mmu_mapping_count),
	RK_RGA_COUNTER(userptr_rga2_mmu_prepare_failure_count),
	RK_RGA_COUNTER(shadow_head_active_count),
	RK_RGA_COUNTER(shadow_tail_active_count),
	RK_RGA_COUNTER(shadow_setup_failure_count),
	RK_RGA_COUNTER(shadow_copy_to_bytes),
	RK_RGA_COUNTER(shadow_copy_from_bytes),
	RK_RGA_COUNTER(unsupported_count),
};

static void rk_rga_debugfs_create_counters(struct rk_rga_service *rga)
{
	const struct rk_rga_debugfs_counter *counter;

	for (u32 i = 0; i < ARRAY_SIZE(rk_rga_debugfs_counters); i++) {
		void *value;

		counter = &rk_rga_debugfs_counters[i];
		value = (void *)&rga->stats + counter->offset;
		if (counter->is_64bit)
			debugfs_create_file(counter->name, 0444,
					    rga->debugfs_root, value,
					    &rk_rga_debugfs_atomic64_fops);
		else
			debugfs_create_atomic_t(counter->name, 0444,
						rga->debugfs_root, value);
	}
}

static void rk_rga_debugfs_create_route_b(struct rk_rga_service *rga)
{
	struct dentry *dir = debugfs_create_dir("route_b", rga->debugfs_root);

	debugfs_create_atomic_t("attempt", 0444, dir,
				&rga->stats.route_b_attempt_count);
	debugfs_create_atomic_t("ok", 0444, dir, &rga->stats.route_b_ok_count);
	debugfs_create_atomic_t("active", 0444, dir,
				&rga->stats.route_b_active_count);
	debugfs_create_bool("force_remap", 0600, dir,
			    &rga->route_b_force_remap);
}

void rk_rga_debugfs_init(struct rk_rga_service *rga)
{
	/* The driver works without the ring: rk_rga_debug_record() checks. */
	rga->debug_events = kcalloc(RK_RGA_DEBUG_EVENT_COUNT,
				    sizeof(*rga->debug_events), GFP_KERNEL);

	rga->debugfs_root = debugfs_create_dir("rk_rga_rewrite", NULL);
	debugfs_create_file("events", 0444, rga->debugfs_root, rga,
			    &rk_rga_debug_events_fops);
	debugfs_create_u32("trace_mask", 0644, rga->debugfs_root,
			   &rga->debug_trace_mask);
	debugfs_create_u32("hw_count", 0444, rga->debugfs_root, &rga->hw_count);
	rk_rga_debugfs_create_counters(rga);
	rk_rga_debugfs_create_route_b(rga);
}

/* Nothing may record an event any more. */
void rk_rga_debugfs_exit(struct rk_rga_service *rga)
{
	debugfs_remove_recursive(rga->debugfs_root);
	kfree(rga->debug_events);
	rga->debug_events = NULL;
}
