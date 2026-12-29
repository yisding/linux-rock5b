/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_DEBUG_H__
#define __MPP_DEBUG_H__

#include "mpp.h"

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
