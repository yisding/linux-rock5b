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
#include "mpp_drv.h"
#include "mpp_rkvdec2.h"
#include "mpp_run.h"
#include "mpp_topology.h"

static int rk_mpp_debugfs_atomic64_get(void *data, u64 *val)
{
	*val = atomic64_read(data);
	return 0;
}

DEFINE_DEBUGFS_ATTRIBUTE(rk_mpp_debugfs_atomic64_fops,
			 rk_mpp_debugfs_atomic64_get, NULL, "%llu\n");

void rk_mpp_debugfs_create_atomic64(const char *name, atomic64_t *value)
{
	debugfs_create_file(name, 0444, rk_mpp_srv.debugfs_root, value,
			    &rk_mpp_debugfs_atomic64_fops);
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

const struct file_operations rk_mpp_debug_events_fops = {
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
	for (i = 0; i < ARRAY_SIZE(rk_mpp_counters); i++)
		seq_printf(s, "%s=%d\n", rk_mpp_counters[i].name,
			   atomic_read(rk_mpp_counter(srv, i)));
	seq_printf(s, "av1_vcd_to_afbc_observed_max_ns=%lld\n",
		   atomic64_read(&srv->av1_vcd_to_afbc_observed_max_ns));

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

const struct file_operations rk_mpp_debug_state_fops = {
	.owner = THIS_MODULE,
	.open = rk_mpp_debug_state_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

void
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

void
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
