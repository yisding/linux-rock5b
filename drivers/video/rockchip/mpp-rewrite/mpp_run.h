/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_RUN_H__
#define __MPP_RUN_H__

#include "mpp.h"
#include "mpp_job.h"

/**
 * struct rk_mpp_hw_activity - what a core is doing
 * @session_id: session of the running job; 0 without one
 * @job_id: its number in the session
 * @client_type: its kind, RK_MPP_DEVICE_BUTT without a job
 * @start_ns: when it started
 * @descriptor: under hard CCU, the address of its descriptor if the hardware got
 *		it, else 0
 */
struct rk_mpp_hw_activity {
	u32 session_id;
	u32 job_id;
	u32 client_type;
	u64 start_ns;
	u32 descriptor;
};

/**
 * struct rk_mpp_end - why a job ends, and which one is meant
 * @reason: what happened
 * @result: what userspace gets, unless something worse has been noted
 * @job: end only this job; NULL: whatever runs
 * @irq_status: set by rk_mpp_slot_claim(): what the interrupt handler had
 *		recorded until then
 */
struct rk_mpp_end {
	enum rk_mpp_end_reason reason;
	int result;
	const struct rk_mpp_job *job;
	u32 irq_status;
};

int rk_mpp_hw_alloc_slot(struct rk_mpp_hw *hw);
bool rk_mpp_hw_is_idle(struct rk_mpp_hw *hw);
bool rk_mpp_hw_runs_generation(struct rk_mpp_hw *hw, u64 generation);
bool rk_mpp_hw_runs_job(struct rk_mpp_hw *hw, const struct rk_mpp_job *job);
void rk_mpp_hw_get_activity(struct rk_mpp_hw *hw,
			    struct rk_mpp_hw_activity *activity);
struct rk_mpp_hw *rk_mpp_hw_get_active_ccu(struct rk_mpp_hw *hw);

int rk_mpp_hw_start_job(struct rk_mpp_hw *hw, struct rk_mpp_job *job);
int rk_mpp_job_may_start(const struct rk_mpp_hw *hw, const struct rk_mpp_job *job);
int rk_mpp_hw_install_job(struct rk_mpp_hw *hw, struct rk_mpp_job *job);
int rk_mpp_job_power_on(struct rk_mpp_hw *hw, struct rk_mpp_job *job);
void rk_mpp_hw_renew_job(struct rk_mpp_hw *hw);
void rk_mpp_hw_arm_watchdog(struct rk_mpp_hw *hw);
void rk_mpp_hw_disarm_watchdog(struct rk_mpp_hw *hw);
void rk_mpp_hw_disarm_watchdog_sync(struct rk_mpp_hw *hw);
u64 rk_mpp_hw_generation(struct rk_mpp_hw *hw);
int rk_mpp_hw_start(struct rk_mpp_hw *hw, u32 value, u32 reg);

struct rk_mpp_job *
rk_mpp_hw_peek_irq_job(struct rk_mpp_hw *hw, u32 *irq_status,
		       u64 *generation, bool *fault_pending);
struct rk_mpp_job *
rk_mpp_hw_take_irq_job(struct rk_mpp_hw *hw, u32 *irq_status,
		       bool *fault_pending);
struct rk_mpp_job *rk_mpp_slot_claim(struct rk_mpp_hw *hw,
				     struct rk_mpp_end *end);
void rk_mpp_slot_unclaim(struct rk_mpp_hw *hw, const struct rk_mpp_end *end);
int rk_mpp_hw_retire(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
		     const struct rk_mpp_end *end, bool stop);
int rk_mpp_hw_end_job(struct rk_mpp_hw *hw, const struct rk_mpp_end *end);
int rk_mpp_hw_end_job_nosync(struct rk_mpp_hw *hw, const struct rk_mpp_end *end);
bool rk_mpp_hw_abort_job(struct rk_mpp_job *job, enum rk_mpp_end_reason reason,
			 int result, bool queue_owner);
int rk_mpp_hw_abort_active(struct rk_mpp_hw *hw, int result,
			   enum rk_mpp_end_reason reason);
void rk_mpp_hw_report_iommu_fault(struct rk_mpp_hw *hw);
void rk_mpp_hw_flush_iommu_fault(struct rk_mpp_hw *hw);

#if IS_ENABLED(CONFIG_KUNIT)
struct rk_mpp_slot;
void rk_mpp_slot_init(struct rk_mpp_hw *hw, struct rk_mpp_slot *slot);
u64 rk_mpp_slot_install_locked(struct rk_mpp_slot *slot, struct rk_mpp_job *job);
struct rk_mpp_job *rk_mpp_slot_clear(struct rk_mpp_hw *hw);
bool rk_mpp_hw_mark_iommu_fault(struct rk_mpp_hw *hw);
bool rk_mpp_hw_abort_defers_to_frame(const struct rk_mpp_hw *hw,
				     enum rk_mpp_end_reason reason);
#endif

#endif /* __MPP_RUN_H__ */
