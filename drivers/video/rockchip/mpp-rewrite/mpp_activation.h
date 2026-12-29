/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MPP_ACTIVATION_H__
#define __MPP_ACTIVATION_H__

#include "mpp.h"

/*
 * An activation says where a job is with its core.  Only the files that start
 * and end jobs need this header; all others use rk_mpp_job_hw().
 */

/*
 * Why a job left its core.  When several things happen to a job,
 * rk_mpp_transition_priority() says which one userspace hears about.
 */
enum rk_mpp_end_reason {
	RK_MPP_END_NONE,
	RK_MPP_END_START_FAILURE,
	RK_MPP_END_IRQ,
	RK_MPP_END_CCU_DONE,
	RK_MPP_END_TIMEOUT,
	RK_MPP_END_IOMMU_FAULT,
	RK_MPP_END_SESSION_RESET,
	RK_MPP_END_SESSION_CLOSE,
	RK_MPP_END_REMOVE,
	RK_MPP_END_SHUTDOWN,
	RK_MPP_END_CCU_DEPENDENT_ABORT,
	RK_MPP_END_COUNT,
};

enum rk_mpp_activation_slot_state {
	RK_MPP_ACTIVATION_UNINSTALLED,
	RK_MPP_ACTIVATION_SLOTTED,
	RK_MPP_ACTIVATION_CLAIMED,
	RK_MPP_ACTIVATION_RETIRED,
};

/*
 * A reference on the activation and on its job.  The generation says which run of
 * the job it is for.
 */
struct rk_mpp_activation_ref {
	struct rk_mpp_activation *activation;
	u64 generation;
};

/*
 * What a claim took out of slot->active: the slot's reference on the job.  It has
 * to be put back, or dropped when the job is off the core.
 */
struct rk_mpp_activation_claim_token {
	struct rk_mpp_activation_ref ref;
	enum rk_mpp_end_reason reason;
};

/* A part of the job, and it lives as long. */
struct rk_mpp_activation {
	refcount_t refs;
	struct rk_mpp_job *job;
	struct rk_mpp_hw *selected_hw;
	enum rk_mpp_activation_slot_state slot_state;
	enum rk_mpp_end_reason transition_reason;
	/* The strongest reason reported so far; written under session->lock. */
	enum rk_mpp_end_reason outcome_reason;
	int outcome_result;
	bool outcome_finalized;
	u64 generation;
	unsigned long watchdog_deadline;
	bool watchdog_deadline_valid;
};

#endif /* __MPP_ACTIVATION_H__ */
