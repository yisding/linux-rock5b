// SPDX-License-Identifier: GPL-2.0-only
/*
 * The debugfs files: state, events, counters.
 *
 * Locking: only trylocks, so that reading never blocks a stuck driver.
 * Does not: change driver state, except clearing the event ring.
 */

#include "mpp.h"
#include "mpp_debug.h"
#include "mpp_debugfs.h"
#include "mpp_rkvdec2.h"
#include "mpp_run.h"
#include "mpp_topology.h"

#define RK_MPP_COUNTER(field) { #field, offsetof(struct rk_mpp_counters, field) }

/* Every plain counter: one file each, and one line in "state". */
static const struct {
	const char *name;
	size_t offset;
} rk_mpp_counter_files[] = {
	RK_MPP_COUNTER(ioctl_count),
	RK_MPP_COUNTER(unsupported_count),
	RK_MPP_COUNTER(rejected_job_count),
	RK_MPP_COUNTER(import_count),
	RK_MPP_COUNTER(submitted_job_count),
	RK_MPP_COUNTER(scheduled_job_count),
	RK_MPP_COUNTER(dispatched_job_count),
	RK_MPP_COUNTER(started_job_count),
	RK_MPP_COUNTER(completed_job_count),
	RK_MPP_COUNTER(failed_job_count),
	RK_MPP_COUNTER(aborted_job_count),
	RK_MPP_COUNTER(reset_count),
	RK_MPP_COUNTER(recovery_failure_count),
	RK_MPP_COUNTER(quarantine_count),
	RK_MPP_COUNTER(reset_deassert_contended_count),
	RK_MPP_COUNTER(reset_deassert_count),
	RK_MPP_COUNTER(irq_count),
	RK_MPP_COUNTER(rkvdec_bus_not_idle_count),
	RK_MPP_COUNTER(spurious_irq_count),
	RK_MPP_COUNTER(queued_job_count),
	RK_MPP_COUNTER(timeout_count),
	RK_MPP_COUNTER(iommu_fault_count),
	RK_MPP_COUNTER(iommu_refresh_count),
	RK_MPP_COUNTER(iommu_idle_fault_count),
	RK_MPP_COUNTER(av1_afbc_irq_count),
	RK_MPP_COUNTER(av1_afbc_prestart_status_count),
	RK_MPP_COUNTER(av1_afbc_stale_status_timeout_count),
	RK_MPP_COUNTER(av1_afbc_before_vcd_count),
	RK_MPP_COUNTER(av1_afbc_observed_at_vcd_count),
	RK_MPP_COUNTER(av1_afbc_after_vcd_count),
	RK_MPP_COUNTER(av1_afbc_not_observed_at_vcd_count),
	RK_MPP_COUNTER(av1_afbc_observed_at_quiesce_count),
	RK_MPP_COUNTER(av1_afbc_not_observed_at_quiesce_count),
	RK_MPP_COUNTER(av1_reset_idle_unproven_count),
};

static const char * const rk_mpp_core_files[RK_MPP_DEBUG_CLIENT_COUNT] = {
	[RK_MPP_DEBUG_CLIENT_AV1] = "av1dec",
	[RK_MPP_DEBUG_CLIENT_RKVDEC] = "rkvdec",
	[RK_MPP_DEBUG_CLIENT_RKVENC] = "rkvenc",
};

static atomic_t *rk_mpp_counter(struct rk_mpp_service *srv, u32 i)
{
	return (void *)&srv->counters + rk_mpp_counter_files[i].offset;
}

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
	seq_printf(s, "recent_events=%u next_event_seq=%llu\n",
		   recent_events, next_event_seq);

	seq_puts(s, "\n# counters\n");
	for (i = 0; i < ARRAY_SIZE(rk_mpp_counter_files); i++)
		seq_printf(s, "%s=%d\n", rk_mpp_counter_files[i].name,
			   atomic_read(rk_mpp_counter(srv, i)));
	seq_printf(s, "av1_vcd_to_afbc_observed_max_ns=%lld\n",
		   atomic64_read(&srv->counters.av1_vcd_to_afbc_observed_max_ns));

	seq_puts(s, "\n# hardware: device hw core online recovery_failed pm_active refs queued irq active_session active_job active_client active_ms ccu_mode\n");
	if (!mutex_trylock(&srv->hw_lock))
		return -EBUSY;
	list_for_each_entry(hw, &srv->hw_list, admit.link) {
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
		irq_status = hw->io.irq_status;
		spin_unlock_irqrestore(&hw->lock, flags);
		active_ms = active_start_ns && snapshot_ns >= active_start_ns ?
			(snapshot_ns - active_start_ns) / NSEC_PER_MSEC : 0;

		if (rk_mpp_rkvdec2_soft_ccu_enabled(hw))
			ccu_mode = "soft";
		else if (rk_mpp_rkvdec2_hard_ccu_enabled(hw))
			ccu_mode = "hard";

		seq_printf(s, "%s %s %d %u %u %u %d %d %#x %u %u %u %llu %s\n",
			   dev_name(hw->dev), hw->match->name, hw->core_id,
			   READ_ONCE(hw->admit.online),
			   READ_ONCE(hw->admit.failed),
			   pm_runtime_active(hw->dev),
			   refcount_read(&hw->admit.refs),
			   atomic_read(&hw->admit.queued), irq_status,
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
			   job->reg_image.reg_words, job->flags,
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

static int rk_mpp_debugfs_ns_get(void *data, u64 *val)
{
	*val = atomic64_read(data);
	return 0;
}

DEFINE_DEBUGFS_ATTRIBUTE(rk_mpp_debugfs_ns_fops, rk_mpp_debugfs_ns_get, NULL,
			 "%llu\n");

static void rk_mpp_debugfs_add_ns(struct dentry *dir, const char *name,
				  atomic64_t *value)
{
	debugfs_create_file(name, 0444, dir, value, &rk_mpp_debugfs_ns_fops);
}

static void
rk_mpp_debugfs_add_core_counts(struct dentry *dir, const char *prefix,
			       atomic_t counters[RK_MPP_DEBUG_CLIENT_COUNT]
						[RK_MPP_CORE_COUNTER_COUNT])
{
	char name[48];
	u32 client, core;

	for (client = 0; client < RK_MPP_DEBUG_CLIENT_COUNT; client++) {
		for (core = 0; core < RK_MPP_CORE_COUNTER_COUNT; core++) {
			snprintf(name, sizeof(name), "%s_%s_core%u_count",
				 prefix, rk_mpp_core_files[client], core);
			debugfs_create_atomic_t(name, 0444, dir,
						&counters[client][core]);
		}
	}
}

static void
rk_mpp_debugfs_add_core_ns(struct dentry *dir, const char *prefix,
			   atomic64_t counters[RK_MPP_DEBUG_CLIENT_COUNT]
					      [RK_MPP_CORE_COUNTER_COUNT])
{
	char name[48];
	u32 client, core;

	for (client = 0; client < RK_MPP_DEBUG_CLIENT_COUNT; client++) {
		for (core = 0; core < RK_MPP_CORE_COUNTER_COUNT; core++) {
			snprintf(name, sizeof(name), "%s_%s_core%u", prefix,
				 rk_mpp_core_files[client], core);
			rk_mpp_debugfs_add_ns(dir, name,
					      &counters[client][core]);
		}
	}
}

void rk_mpp_debugfs_init(struct rk_mpp_service *srv)
{
	struct rk_mpp_counters *counters = &srv->counters;
	struct dentry *dir;
	u32 i;

	dir = debugfs_create_dir("rk_mpp_rewrite", NULL);
	srv->debugfs_root = dir;

	debugfs_create_file("state", 0400, dir, srv, &rk_mpp_debug_state_fops);
	debugfs_create_file("events", 0600, dir, srv,
			    &rk_mpp_debug_events_fops);
	debugfs_create_u32("trace_mask", 0644, dir, &srv->debug_trace_mask);
	debugfs_create_u32("hw_support", 0444, dir, &srv->hw_support);
	debugfs_create_u32("bound_hw_count", 0444, dir, &srv->bound_hw_count);

	for (i = 0; i < ARRAY_SIZE(rk_mpp_counter_files); i++)
		debugfs_create_atomic_t(rk_mpp_counter_files[i].name, 0444, dir,
					rk_mpp_counter(srv, i));
	rk_mpp_debugfs_add_core_counts(dir, "scheduled",
				       counters->scheduled_core_count);
	rk_mpp_debugfs_add_core_counts(dir, "dispatched",
				       counters->dispatched_core_count);
	rk_mpp_debugfs_add_core_counts(dir, "reset",
				       counters->reset_core_count);
	rk_mpp_debugfs_add_core_counts(dir, "reset_deassert",
				       counters->reset_deassert_core_count);
	rk_mpp_debugfs_add_core_counts(dir, "started",
				       counters->started_core_count);

	rk_mpp_debugfs_add_ns(dir, "hw_total_ns", &counters->hw_total_ns);
	rk_mpp_debugfs_add_ns(dir, "hw_max_ns", &counters->hw_max_ns);
	rk_mpp_debugfs_add_core_ns(dir, "hw_total_ns",
				   counters->hw_total_core_ns);
	rk_mpp_debugfs_add_core_ns(dir, "hw_max_ns", counters->hw_max_core_ns);
	rk_mpp_debugfs_add_ns(dir, "av1_vcd_to_afbc_observed_max_ns",
			      &counters->av1_vcd_to_afbc_observed_max_ns);
}

void rk_mpp_debugfs_exit(struct rk_mpp_service *srv)
{
	debugfs_remove_recursive(srv->debugfs_root);
}
