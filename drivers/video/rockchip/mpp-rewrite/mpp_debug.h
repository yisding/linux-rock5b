/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_DEBUG_H__
#define __MPP_DEBUG_H__

/*
 * Part of mpp.h: struct rk_mpp_hw and struct rk_mpp_service contain structures
 * from here by value.
 */
#ifndef __MPP_H__
#error "include mpp.h instead"
#endif

#define RK_MPP_CORE_COUNTER_COUNT	4
#define RK_MPP_DEBUG_EVENT_COUNT	64

enum rk_mpp_debug_event_type {
	RK_MPP_DEBUG_REQUEST_FAIL,
	RK_MPP_DEBUG_SELECT_FAIL,
	RK_MPP_DEBUG_TRANSLATE_FAIL,
	RK_MPP_DEBUG_RCB_FAIL,
	RK_MPP_DEBUG_SUBMIT_FAIL,
	RK_MPP_DEBUG_POLL_FAIL,
	RK_MPP_DEBUG_QUEUED,
	RK_MPP_DEBUG_DISPATCH,
	RK_MPP_DEBUG_STARTED,
	RK_MPP_DEBUG_IRQ,
	RK_MPP_DEBUG_DONE,
	RK_MPP_DEBUG_TIMEOUT,
	RK_MPP_DEBUG_IOMMU_FAULT,
	RK_MPP_DEBUG_ABORT,
	RK_MPP_DEBUG_SPURIOUS_IRQ,
};

struct rk_mpp_debug_event {
	u64 seq;
	u64 timestamp_ns;
	u64 data;
	u32 session_id;
	u32 job_id;
	u32 client_type;
	u32 irq_status;
	s32 core_id;
	s32 result;
	u8 type;
	char hw_name[20];
	char dev_name[32];
};

enum rk_mpp_debug_client {
	RK_MPP_DEBUG_CLIENT_AV1,
	RK_MPP_DEBUG_CLIENT_RKVDEC,
	RK_MPP_DEBUG_CLIENT_RKVENC,
	RK_MPP_DEBUG_CLIENT_COUNT,
};

/*
 * Everything the driver counts.  A field and its debugfs file have the same
 * name; the per-core arrays make one file for each codec and core.
 */
struct rk_mpp_counters {
	/* Requests from userspace. */
	atomic_t ioctl_count;
	atomic_t unsupported_count;
	atomic_t rejected_job_count;
	atomic_t import_count;
	/* Jobs. */
	atomic_t submitted_job_count;
	atomic_t scheduled_job_count;
	atomic_t dispatched_job_count;
	atomic_t started_job_count;
	atomic_t completed_job_count;
	atomic_t failed_job_count;
	atomic_t aborted_job_count;
	atomic_t queued_job_count;
	atomic_t timeout_count;
	/* Interrupts, resets and recovery. */
	atomic_t irq_count;
	atomic_t spurious_irq_count;
	atomic_t rkvdec_bus_not_idle_count;
	atomic_t reset_count;
	atomic_t reset_deassert_count;
	atomic_t reset_deassert_contended_count;
	atomic_t recovery_failure_count;
	atomic_t iommu_fault_count;
	atomic_t iommu_idle_fault_count;
	atomic_t iommu_refresh_count;
	/* The compressor behind the AV1 decoder. */
	atomic_t av1_afbc_irq_count;
	atomic_t av1_afbc_prestart_status_count;
	atomic_t av1_afbc_stale_status_timeout_count;
	atomic_t av1_afbc_before_vcd_count;
	atomic_t av1_afbc_after_vcd_count;
	atomic_t av1_afbc_observed_at_vcd_count;
	atomic_t av1_afbc_not_observed_at_vcd_count;
	atomic_t av1_afbc_observed_at_quiesce_count;
	atomic_t av1_afbc_not_observed_at_quiesce_count;
	atomic_t av1_reset_idle_unproven_count;
	atomic64_t av1_vcd_to_afbc_observed_max_ns;
	/* Time the hardware spent on jobs. */
	atomic64_t hw_total_ns;
	atomic64_t hw_max_ns;
	/* The same, for each core. */
	atomic_t scheduled_core_count[RK_MPP_DEBUG_CLIENT_COUNT]
				     [RK_MPP_CORE_COUNTER_COUNT];
	atomic_t dispatched_core_count[RK_MPP_DEBUG_CLIENT_COUNT]
				      [RK_MPP_CORE_COUNTER_COUNT];
	atomic_t started_core_count[RK_MPP_DEBUG_CLIENT_COUNT]
				   [RK_MPP_CORE_COUNTER_COUNT];
	atomic_t reset_core_count[RK_MPP_DEBUG_CLIENT_COUNT]
				 [RK_MPP_CORE_COUNTER_COUNT];
	atomic_t reset_deassert_core_count[RK_MPP_DEBUG_CLIENT_COUNT]
					  [RK_MPP_CORE_COUNTER_COUNT];
	atomic64_t hw_total_core_ns[RK_MPP_DEBUG_CLIENT_COUNT]
				   [RK_MPP_CORE_COUNTER_COUNT];
	atomic64_t hw_max_core_ns[RK_MPP_DEBUG_CLIENT_COUNT]
				 [RK_MPP_CORE_COUNTER_COUNT];
};

const char *rk_mpp_debug_event_name(enum rk_mpp_debug_event_type type);
void
rk_mpp_debug_record_values(struct rk_mpp_service *srv, struct rk_mpp_hw *hw,
			   enum rk_mpp_debug_event_type type,
			   u32 session_id, u32 job_id, u32 client_type,
			   int result, u32 irq_status, u64 data);
void rk_mpp_debug_record_job(struct rk_mpp_job *job,
			     enum rk_mpp_debug_event_type type,
			     int result, u32 irq_status, u64 data);
void rk_mpp_debug_record_active(struct rk_mpp_hw *hw,
				enum rk_mpp_debug_event_type type,
				int result, u32 irq_status, u64 data);
void
rk_mpp_count_core(atomic_t counters[RK_MPP_DEBUG_CLIENT_COUNT]
				   [RK_MPP_CORE_COUNTER_COUNT],
		  const struct rk_mpp_hw *hw);
void rk_mpp_atomic64_max(atomic64_t *counter, u64 value);
void rk_mpp_job_note_hw_done(struct rk_mpp_job *job);
void rk_mpp_job_record_hw_stats(struct rk_mpp_job *job);
void rk_mpp_count_scheduled_core(struct rk_mpp_job *job);
void rk_mpp_count_dispatched_core(struct rk_mpp_job *job);
void rk_mpp_count_started_core(struct rk_mpp_job *job);
void rk_mpp_count_spurious_irq(struct rk_mpp_hw *hw, u32 irq_status);

#if IS_ENABLED(CONFIG_KUNIT)
void rk_mpp_debug_ring_push(struct rk_mpp_service *srv,
			    struct rk_mpp_debug_event *event);
int rk_mpp_core_counter_index(const struct rk_mpp_hw *hw);
void
rk_mpp_count_core_ns(atomic64_t counters[RK_MPP_DEBUG_CLIENT_COUNT]
					[RK_MPP_CORE_COUNTER_COUNT],
		     const struct rk_mpp_hw *hw, u64 value, bool max);
#endif

#endif /* __MPP_DEBUG_H__ */
