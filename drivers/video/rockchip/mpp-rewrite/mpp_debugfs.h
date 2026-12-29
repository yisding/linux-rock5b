/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_DEBUGFS_H__
#define __MPP_DEBUGFS_H__

#include "mpp.h"

#define RK_MPP_COUNTER(field) { #field, offsetof(struct rk_mpp_service, field) }

/* Every plain counter: one debugfs file each, and one line in "state". */
static const struct {
	const char *name;
	size_t offset;
} rk_mpp_counters[] = {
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

static inline atomic_t *rk_mpp_counter(struct rk_mpp_service *srv, u32 i)
{
	return (void *)srv + rk_mpp_counters[i].offset;
}

void rk_mpp_debugfs_create_atomic64(const char *name, atomic64_t *value);
extern const struct file_operations rk_mpp_debug_events_fops;
extern const struct file_operations rk_mpp_debug_state_fops;
void
rk_mpp_debugfs_create_core_counts(const char *prefix,
				  atomic_t counters[RK_MPP_DEBUG_CLIENT_COUNT]
						   [RK_MPP_CORE_COUNTER_COUNT]);
void
rk_mpp_debugfs_create_core_times(const char *prefix,
				 atomic64_t counters[RK_MPP_DEBUG_CLIENT_COUNT]
						    [RK_MPP_CORE_COUNTER_COUNT]);

#endif /* __MPP_DEBUGFS_H__ */
