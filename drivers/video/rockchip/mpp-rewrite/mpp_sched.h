/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_SCHED_H__
#define __MPP_SCHED_H__

#include "mpp.h"

int rk_mpp_job_select_hw(struct rk_mpp_job *job);
int rk_mpp_job_submit(struct rk_mpp_job *job);
bool rk_mpp_job_dequeue(struct rk_mpp_job *job);
void
rk_mpp_hw_abort_queued(struct rk_mpp_hw *hw, int result,
		       enum rk_mpp_activation_transition_reason reason);
void
rk_mpp_hw_abort_ccu_queued(struct rk_mpp_hw *ccu, int result,
			   enum rk_mpp_activation_transition_reason reason);
void rk_mpp_scheduler_work(struct work_struct *work);

#if IS_ENABLED(CONFIG_KUNIT)
int rk_mpp_job_queue_current_locked(struct rk_mpp_job *job);
struct rk_mpp_job *
rk_mpp_scheduler_take_job(struct rk_mpp_service *srv);
#endif

#endif /* __MPP_SCHED_H__ */
