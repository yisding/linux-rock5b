/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_JOB_H__
#define __MPP_JOB_H__

#include "mpp.h"

int rk_mpp_job_alloc_result(struct rk_mpp_job *job);
bool
rk_mpp_transition_yields_to_fault(enum rk_mpp_activation_transition_reason reason);
void rk_mpp_job_get(struct rk_mpp_job *job);
void rk_mpp_job_put(struct rk_mpp_job *job);
void rk_mpp_job_init(struct rk_mpp_job *job,
		     struct rk_mpp_session *session);
bool
rk_mpp_job_note_terminal_reason_locked(struct rk_mpp_job *job,
				       enum rk_mpp_activation_transition_reason reason,
				       int result);
bool rk_mpp_job_outcome_finalized_locked(struct rk_mpp_job *job);
bool rk_mpp_job_complete(struct rk_mpp_job *job, int result);

#if IS_ENABLED(CONFIG_KUNIT)
void rk_mpp_reg_result_release(struct rk_mpp_reg_result *result);
bool
rk_mpp_activation_note_reason(struct rk_mpp_activation *activation,
			      enum rk_mpp_activation_transition_reason reason,
			      int result);
void rk_mpp_job_release_activation_storage(struct rk_mpp_job *job);
bool
rk_mpp_activation_finalize_result(struct rk_mpp_job *job, int result,
				  int *final_result);
#endif

#endif /* __MPP_JOB_H__ */
